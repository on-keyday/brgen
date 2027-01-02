// Package quic is a small QUIC v1 endpoint (RFC 9000, RFC 9001) for the echo app: Initial,
// Handshake and 1-RTT packets, bidirectional streams, flow control, and the simplest loss
// recovery (a lost packet's frames are sent again). The TLS handshake is crypto/tls
// (QUICClient / QUICServer); the packets and frames are the code generated from the .bgn of
// example/; packet protection is internal/protect. Not done: 0-RTT, Retry, key update,
// connection migration, congestion control (a fixed amount in flight), version negotiation.
package quic

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/tls"
	"errors"
	"fmt"
	"net"
	"sort"
	"sync"
	"time"

	"brgen.sample/quicecho/internal/protect"
)

// Config is the configuration of an endpoint.
type Config struct {
	TLS         *tls.Config   // NextProtos must be set: QUIC needs ALPN
	IdleTimeout time.Duration // default 10 s
	Logf        func(format string, a ...any)
}

const (
	ptoBase      = 100 * time.Millisecond // there is no RTT estimate: loopback is the path
	maxPTOCount  = 6
	inFlightCap  = 64 * maxDatagram // in place of congestion control
	streamWindow = 1 << 20
	connWindow   = 4 << 20
	maxStreams   = 16
)

// ErrClosed is the error of a connection that is closed.
var ErrClosed = errors.New("quic: connection closed")

// PeerError is the error of a connection that the peer closed with CONNECTION_CLOSE.
type PeerError struct {
	App    bool // the error code is of the application (0x1d), else of the transport (0x1c)
	Code   uint64
	Reason string
}

func (e *PeerError) Error() string {
	kind := "transport"
	if e.App {
		kind = "application"
	}
	return fmt.Sprintf("quic: closed by the peer: %s error %#x %q", kind, e.Code, e.Reason)
}

// Conn is a QUIC connection.
type Conn struct {
	mu       sync.Mutex
	cond     *sync.Cond // any change that Read or Dial may wait for
	isClient bool
	conf     *Config
	pc       net.PacketConn
	peer     net.Addr
	tls      *tls.QUICConn
	spaces   [spaceCount]*pnSpace

	localCID     []byte
	peerCID      []byte // the Destination Connection ID of the packets sent
	peerCIDKnown bool   // client: the server chose it
	originalDCID []byte // the Destination Connection ID of the first Initial of the client
	local        transportParams
	peerParams   *transportParams

	handshakeComplete  bool
	handshakeConfirmed bool
	validated          bool // server: the client's address (RFC 9000 section 8.1)
	bytesRecv          int
	bytesSent          int

	// flow control (RFC 9000 section 4)
	peerMaxData uint64 // of the data sent on all streams
	sentData    uint64
	maxData     uint64 // the limit sent to the peer
	recvData    uint64 // the largest offsets received on all streams
	consumed    uint64 // read by the application
	sendMaxData bool

	streams        map[uint64]*Stream
	nextStreamID   uint64
	peerMaxStreams uint64
	accept         chan *Stream

	inFlight int
	ptoCount int
	lastRecv time.Time

	closing      bool // CONNECTION_CLOSE sent: it is sent again for a packet that comes
	closeFrame   func(space) []byte
	closeUntil   time.Time
	err          error         // why the connection ended or ends
	done         chan struct{} // closed when the connection has ended
	doneOnce     sync.Once
	established  chan struct{}
	wake         chan struct{}
	in           chan []byte
	onEnd        func()
	closedSpaces [spaceCount]bool
}

func newConn(isClient bool, pc net.PacketConn, peer net.Addr, conf *Config) *Conn {
	c := &Conn{
		isClient:    isClient,
		conf:        conf,
		pc:          pc,
		peer:        peer,
		localCID:    randomCID(),
		streams:     map[uint64]*Stream{},
		accept:      make(chan *Stream, maxStreams),
		done:        make(chan struct{}),
		established: make(chan struct{}),
		wake:        make(chan struct{}, 1),
		in:          make(chan []byte, 256),
		lastRecv:    time.Now(),
		maxData:     connWindow,
		validated:   isClient,
	}
	c.cond = sync.NewCond(&c.mu)
	for i := range c.spaces {
		c.spaces[i] = newPNSpace()
	}
	if !isClient {
		c.nextStreamID = 1 // server-initiated bidirectional streams
	}
	idle := conf.IdleTimeout
	if idle == 0 {
		idle = 10 * time.Second
	}
	c.local = transportParams{
		initialSCID:     c.localCID,
		maxIdleTimeout:  uint64(idle / time.Millisecond),
		maxData:         connWindow,
		maxStreamDataBL: streamWindow,
		maxStreamDataBR: streamWindow,
		maxStreamsBidi:  maxStreams,
	}
	return c
}

func randomCID() []byte {
	b := make([]byte, cidLength)
	if _, err := rand.Read(b); err != nil {
		panic(err)
	}
	return b
}

func (c *Conn) logf(format string, a ...any) {
	if c.conf.Logf != nil {
		side := "server"
		if c.isClient {
			side = "client"
		}
		c.conf.Logf(side+": "+format, a...)
	}
}

// Dial makes a connection to a server over pc, which the connection reads from until it is
// closed; the caller closes pc after the connection.
func Dial(ctx context.Context, pc net.PacketConn, peer net.Addr, conf *Config) (*Conn, error) {
	c := newConn(true, pc, peer, conf)
	c.originalDCID = randomCID()
	c.peerCID = c.originalDCID
	client, server := protect.InitialKeys(c.originalDCID)
	c.spaces[spaceInitial].send, c.spaces[spaceInitial].recv = client, server
	c.tls = tls.QUICClient(&tls.QUICConfig{TLSConfig: conf.TLS})
	c.tls.SetTransportParameters(c.local.marshal())
	if err := c.tls.Start(ctx); err != nil {
		return nil, err
	}
	c.mu.Lock()
	err := c.processTLSEvents()
	c.mu.Unlock()
	if err != nil {
		return nil, err
	}
	go c.readLoop()
	go c.run()
	select {
	case <-c.established:
		return c, nil
	case <-c.done:
		return nil, c.err
	case <-ctx.Done():
		c.CloseWithError(errInternal, "dial canceled")
		return nil, ctx.Err()
	}
}

func (c *Conn) readLoop() {
	buf := make([]byte, 65536)
	for {
		n, addr, err := c.pc.ReadFrom(buf)
		if err != nil {
			c.mu.Lock()
			c.end(ErrClosed)
			c.mu.Unlock()
			return
		}
		if addr.String() != c.peer.String() {
			continue
		}
		select {
		case c.in <- append([]byte(nil), buf[:n]...):
		default: // the connection is behind: the datagram is lost
		}
		select {
		case <-c.done:
			return
		default:
		}
	}
}

// run is the loop of the connection: datagrams, timers, and what the application asks.
func (c *Conn) run() {
	timer := time.NewTimer(time.Hour)
	defer timer.Stop()
	for {
		c.mu.Lock()
		c.flush()
		next := c.nextTimeout()
		c.mu.Unlock()
		timer.Reset(time.Until(next))
		select {
		case <-c.done:
			return
		case d := <-c.in:
			c.mu.Lock()
			c.handleDatagram(d)
			c.mu.Unlock()
		case <-c.wake:
		case <-timer.C:
			c.mu.Lock()
			c.onTimeout()
			c.mu.Unlock()
		}
	}
}

func (c *Conn) poke() {
	select {
	case c.wake <- struct{}{}:
	default:
	}
}

// end finishes the connection; err is why.
func (c *Conn) end(err error) {
	c.doneOnce.Do(func() {
		if c.err == nil {
			c.err = err
		}
		close(c.done)
		if c.tls != nil {
			c.tls.Close()
		}
		if c.onEnd != nil {
			c.onEnd()
		}
		c.cond.Broadcast()
	})
}

func (c *Conn) ended() bool {
	select {
	case <-c.done:
		return true
	default:
		return false
	}
}

// Done is closed when the connection has ended.
func (c *Conn) Done() <-chan struct{} { return c.done }

// Err is why the connection ended.
func (c *Conn) Err() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.err
}

func (c *Conn) pto() time.Duration {
	return ptoBase << c.ptoCount
}

func (c *Conn) nextTimeout() time.Time {
	idle := time.Duration(c.local.maxIdleTimeout) * time.Millisecond
	next := c.lastRecv.Add(idle)
	if c.closing {
		return c.closeUntil
	}
	for _, s := range c.spaces {
		if len(s.sent) > 0 {
			if t := s.sent[len(s.sent)-1].time.Add(c.pto()); t.Before(next) {
				next = t
			}
		}
	}
	return next
}

func (c *Conn) onTimeout() {
	now := time.Now()
	if c.closing {
		if !now.Before(c.closeUntil) {
			c.end(c.err)
		}
		return
	}
	if idle := time.Duration(c.local.maxIdleTimeout) * time.Millisecond; now.Sub(c.lastRecv) >= idle {
		c.logf("idle timeout")
		c.end(fmt.Errorf("quic: idle timeout: %w", ErrClosed))
		return
	}
	// a probe timeout (RFC 9002 section 6.2, simplified): the packets of the space not
	// acknowledged in time are lost, and their frames go again
	fired := false
	for sp, s := range c.spaces {
		if len(s.sent) == 0 || now.Before(s.sent[len(s.sent)-1].time.Add(c.pto())) {
			continue
		}
		c.logf("PTO %v: %d packets", space(sp), len(s.sent))
		lost := s.sent
		s.sent = nil
		for _, p := range lost {
			c.lost(space(sp), p)
		}
		s.sendPing = true
		fired = true
	}
	if fired && c.ptoCount < maxPTOCount {
		c.ptoCount++
	}
}

// discard drops the keys of a space (RFC 9001 section 4.9).
func (c *Conn) discard(sp space) {
	s := c.spaces[sp]
	if s.discarded {
		return
	}
	s.discarded = true
	s.send, s.recv = nil, nil
	for _, p := range s.sent {
		c.inFlight -= p.size
	}
	s.sent = nil
	s.cryptoLost = nil
	s.ackNeeded = false
	c.logf("%v keys discarded", sp)
}

// closeWith closes the connection because of err (a *transportError, or the application's).
func (c *Conn) closeWith(err error) {
	if c.closing || c.ended() {
		return
	}
	var te *transportError
	app := false
	code, frameType, reason := uint64(errInternal), uint64(0), err.Error()
	var ae *appError
	switch {
	case errors.As(err, &te):
		code, frameType, reason = te.code, te.frame, te.reason
	case errors.As(err, &ae):
		app, code, reason = true, ae.code, ae.reason
	}
	c.logf("closing: %v", err)
	if c.err == nil {
		c.err = err
	}
	c.closing = true
	c.closeUntil = time.Now().Add(3 * c.pto())
	c.closeFrame = func(sp space) []byte {
		if sp != spaceApp && app { // the application's reason is not told before 1-RTT (RFC 9000 section 10.2.3)
			return appendClose(nil, false, errApplication, 0, "")
		}
		return appendClose(nil, app, code, frameType, reason)
	}
	c.sendClose()
	c.cond.Broadcast()
}

const errApplication = 0x0c // APPLICATION_ERROR

type appError struct {
	code   uint64
	reason string
}

func (e *appError) Error() string { return fmt.Sprintf("application error %#x: %s", e.code, e.reason) }

// CloseWithError closes the connection with an error code of the application.
func (c *Conn) CloseWithError(code uint64, reason string) {
	c.mu.Lock()
	c.closeWith(&appError{code, reason})
	c.mu.Unlock()
	c.poke()
}

// Close closes the connection (application error 0) and waits until it has ended.
func (c *Conn) Close() error {
	c.CloseWithError(0, "")
	<-c.done
	return nil
}

// sendClose sends CONNECTION_CLOSE in every space there are keys for.
func (c *Conn) sendClose() {
	var d []byte
	for sp := spaceInitial; sp < spaceCount; sp++ {
		s := c.spaces[sp]
		if s.discarded || s.send == nil {
			continue
		}
		if sp == spaceApp && !c.handshakeComplete && c.isClient {
			continue
		}
		pkt, err := c.protectPacket(sp, c.closeFrame(sp), 0)
		if err != nil {
			continue
		}
		d = append(d, pkt...)
	}
	if len(d) > 0 {
		c.write(d)
	}
}

func (c *Conn) write(d []byte) {
	c.bytesSent += len(d)
	if _, err := c.pc.WriteTo(d, c.peer); err != nil {
		c.logf("write: %v", err)
	}
}

// protectPacket makes a packet of sp with a payload, padded by pad bytes.
func (c *Conn) protectPacket(sp space, payload []byte, pad int) ([]byte, error) {
	s := c.spaces[sp]
	pn := s.nextPN
	s.nextPN++
	pnLen := protect.PacketNumberLength(pn, s.largestAcked)
	payload = append(payload, make([]byte, pad)...)
	for pnLen+len(payload) < 4 { // the sample of header protection (RFC 9001 section 5.4.2)
		payload = append(payload, 0)
	}
	o := &outPacket{typ: sp.packetType(), dcid: c.peerCID, scid: c.localCID, pn: pn, pnLen: pnLen, payload: payload}
	h, err := headerOf(o)
	if err != nil {
		return nil, err
	}
	return s.send.Protect(h, pnLen, pn, payload)
}

func (c *Conn) handleDatagram(d []byte) {
	if c.ended() {
		return
	}
	c.bytesRecv += len(d)
	hs, err := parseDatagram(d)
	if err != nil && len(hs) == 0 {
		c.logf("datagram of %d bytes dropped: %v", len(d), err)
	}
	for _, h := range hs {
		if c.ended() {
			return
		}
		c.handlePacket(h, len(d))
	}
}

func (c *Conn) handlePacket(h header, datagramSize int) {
	if h.typ == typeZeroRTT || h.typ == typeRetry {
		return
	}
	sp := h.typ.space()
	s := c.spaces[sp]
	if s.discarded || s.recv == nil {
		return
	}
	if !bytes.Equal(h.dcid, c.localCID) && !(!c.isClient && bytes.Equal(h.dcid, c.originalDCID)) {
		return
	}
	if h.typ == typeInitial && !c.isClient && datagramSize < maxDatagram {
		return // RFC 9000 section 14.1
	}
	u, err := s.recv.Unprotect(h.packet, h.pnOffset, s.largestRecv)
	if err != nil {
		c.logf("%v packet dropped: %v", h.typ, err)
		return
	}
	if s.received.contains(u.PN) || s.received.below(u.PN) {
		return // a packet again
	}
	c.lastRecv = time.Now()
	if c.closing {
		c.sendClose()
		return
	}
	// the reserved bits, once header protection is off (RFC 9000 section 17.2 and 17.3.1)
	reserved := byte(0x0c)
	if h.typ == typeOneRTT {
		reserved = 0x18
	}
	if u.Header[0]&reserved != 0 {
		c.closeWith(protocolError(errProtocolViolation, "reserved bits are %#x", u.Header[0]&reserved))
		return
	}
	frames, err := parseFrames(u.Payload)
	if err == nil && len(frames) == 0 {
		err = protocolError(errProtocolViolation, "a packet without frames")
	}
	if err != nil {
		c.closeWith(err)
		return
	}
	if c.isClient && !c.peerCIDKnown && h.typ == typeInitial {
		c.peerCID = append([]byte(nil), h.scid...) // RFC 9000 section 7.2
		c.peerCIDKnown = true
	}
	if !c.isClient && h.typ == typeHandshake {
		c.validated = true      // RFC 9000 section 8.1
		c.discard(spaceInitial) // RFC 9001 section 4.9.1
	}
	s.received.add(u.PN)
	if int64(u.PN) > s.largestRecv {
		s.largestRecv = int64(u.PN)
	}
	for _, f := range frames {
		if !f.ackOnly {
			s.ackNeeded = true
		}
		if err := c.handleFrame(sp, f); err != nil {
			c.closeWith(err)
			return
		}
		if c.closing || c.ended() {
			return
		}
	}
}

func (c *Conn) handleFrame(sp space, f frame) error {
	s := c.spaces[sp]
	// the frames of the Initial and Handshake packets (RFC 9000 section 12.4)
	if sp != spaceApp && !(f.typ <= 0x03 || f.typ == 0x06 || f.typ == 0x1c) {
		return &transportError{code: errProtocolViolation, frame: f.typ, reason: fmt.Sprintf("frame %#x in a %v packet", f.typ, sp)}
	}
	switch {
	case f.ack != nil:
		return c.onAck(sp, f)
	case f.typ == 0x06: // CRYPTO
		if f.offset+uint64(len(f.data)) > s.cryptoIn.offset+65536 {
			return &transportError{code: 0x0d, frame: f.typ, reason: "CRYPTO data too far ahead"} // CRYPTO_BUFFER_EXCEEDED
		}
		if data := s.cryptoIn.push(f.offset, f.data); len(data) > 0 {
			if err := c.tls.HandleData(sp.level(), data); err != nil {
				return tlsError(err)
			}
			return c.processTLSEvents()
		}
	case f.isStream:
		return c.onStreamFrame(f)
	case f.typ == 0x10: // MAX_DATA
		c.peerMaxData = max(c.peerMaxData, f.offset)
	case f.typ == 0x11: // MAX_STREAM_DATA
		if st := c.streams[f.stream]; st != nil {
			st.peerMax = max(st.peerMax, f.offset)
		}
	case f.typ == 0x12: // MAX_STREAMS (bidirectional)
		c.peerMaxStreams = max(c.peerMaxStreams, f.offset)
	case f.typ == 0x1c || f.typ == 0x1d: // CONNECTION_CLOSE: the draining state (RFC 9000 section 10.2.2)
		err := &PeerError{App: f.typ == 0x1d, Code: f.offset, Reason: string(f.reason)}
		c.logf("%v", err)
		c.end(err)
	case f.typ == 0x1e: // HANDSHAKE_DONE
		if !c.isClient {
			return &transportError{code: errProtocolViolation, frame: f.typ, reason: "HANDSHAKE_DONE from a client"}
		}
		c.handshakeConfirmed = true
		c.discard(spaceHandshake) // RFC 9001 section 4.9.2
	}
	return nil
}

func tlsError(err error) error {
	var alert tls.AlertError
	if errors.As(err, &alert) {
		return &transportError{code: errCryptoBase + uint64(alert), reason: err.Error()}
	}
	return &transportError{code: errInternal, reason: err.Error()}
}

func (c *Conn) processTLSEvents() error {
	for {
		e := c.tls.NextEvent()
		switch e.Kind {
		case tls.QUICNoEvent:
			return nil
		case tls.QUICSetReadSecret, tls.QUICSetWriteSecret:
			sp, ok := spaceOf(e.Level)
			if !ok {
				continue
			}
			keys, err := protect.NewKeys(e.Suite, e.Data)
			if err != nil {
				return &transportError{code: errInternal, reason: err.Error()}
			}
			if e.Kind == tls.QUICSetReadSecret {
				c.spaces[sp].recv = keys
			} else {
				c.spaces[sp].send = keys
			}
		case tls.QUICWriteData:
			sp, ok := spaceOf(e.Level)
			if ok {
				c.spaces[sp].cryptoOut = append(c.spaces[sp].cryptoOut, e.Data...)
			}
		case tls.QUICTransportParameters:
			p, err := parseTransportParams(e.Data)
			if err != nil {
				return err
			}
			if err := p.checkConnectionIDs(c.isClient, c.peerCID, c.originalDCID); err != nil {
				return err
			}
			c.peerParams = p
			c.peerMaxData = p.maxData
			c.peerMaxStreams = p.maxStreamsBidi
			c.logf("peer transport parameters: %v", p)
		case tls.QUICHandshakeDone:
			c.handshakeComplete = true
			if !c.isClient {
				c.handshakeConfirmed = true // RFC 9001 section 4.1.2
				c.spaces[spaceApp].handshakeDone = true
				c.discard(spaceHandshake)
			}
			close(c.established)
			c.cond.Broadcast()
		}
	}
}

func (c *Conn) onAck(sp space, f frame) error {
	s := c.spaces[sp]
	ranges, err := ackedRanges(f.ack)
	if err != nil {
		return err
	}
	if ranges[0].last >= s.nextPN {
		return &transportError{code: errProtocolViolation, frame: f.typ, reason: fmt.Sprintf("ACK of packet %d, not sent", ranges[0].last)}
	}
	acked := func(pn uint64) bool {
		for _, r := range ranges {
			if r.first <= pn && pn <= r.last {
				return true
			}
		}
		return false
	}
	kept := s.sent[:0]
	newly := false
	for _, p := range s.sent {
		if acked(p.pn) {
			c.inFlight -= p.size
			newly = true
			continue
		}
		kept = append(kept, p)
	}
	s.sent = kept
	if int64(ranges[0].last) > s.largestAcked {
		s.largestAcked = int64(ranges[0].last)
	}
	if newly {
		c.ptoCount = 0
	}
	// lost by the packet threshold (RFC 9002 section 6.1.1)
	kept = s.sent[:0]
	for _, p := range s.sent {
		if int64(p.pn)+3 <= s.largestAcked {
			c.lost(sp, p)
			continue
		}
		kept = append(kept, p)
	}
	s.sent = kept
	return nil
}

// lost puts the frames of a lost packet to be sent again.
func (c *Conn) lost(sp space, p *sentPacket) {
	s := c.spaces[sp]
	c.inFlight -= p.size
	for _, r := range p.frames {
		switch r.kind {
		case retransmitCrypto:
			s.cryptoLost = append(s.cryptoLost, byteRange{r.offset, r.length})
		case retransmitStream:
			if st := c.streams[r.stream]; st != nil {
				st.lost = append(st.lost, streamRange{byteRange{r.offset, r.length}, r.fin})
			}
		case retransmitHandshakeDone:
			s.handshakeDone = true
		case retransmitMaxData:
			c.sendMaxData = true
		case retransmitMaxStreamData:
			if st := c.streams[r.stream]; st != nil {
				st.sendMaxStreamData = true
			}
		}
	}
}

// flush sends what there is to send.
func (c *Conn) flush() {
	if c.closing || c.ended() {
		return
	}
	for i := 0; i < 64; i++ {
		d := c.datagram()
		if d == nil {
			return
		}
		c.write(d)
	}
	c.poke() // more to send: come back
}

// datagram makes the next datagram to send, or nil if there is nothing.
func (c *Conn) datagram() []byte {
	room := maxDatagram
	if !c.validated { // the amplification limit (RFC 9000 section 8.1)
		room = min(room, 3*c.bytesRecv-c.bytesSent)
		if room < 64 {
			return nil
		}
	}
	type built struct {
		sp        space
		payload   []byte
		frames    []retransmittable
		eliciting bool
	}
	var pkts []built
	used := 0
	for sp := spaceInitial; sp < spaceCount; sp++ {
		s := c.spaces[sp]
		if s.discarded || s.send == nil {
			continue
		}
		if sp == spaceApp && c.isClient && !c.handshakeComplete {
			continue
		}
		avail := room - used - headerLength(sp.packetType(), c.peerCID, c.localCID, nil, 4) - protect.Overhead
		if avail < 32 {
			break
		}
		payload, frames, eliciting := c.frames(sp, avail)
		if len(payload) == 0 {
			continue
		}
		pnLen := protect.PacketNumberLength(s.nextPN, s.largestAcked) // as protectPacket chooses it
		used += headerLength(sp.packetType(), c.peerCID, c.localCID, nil, pnLen) + max(len(payload), 4-pnLen) + protect.Overhead
		pkts = append(pkts, built{sp, payload, frames, eliciting})
	}
	if len(pkts) == 0 {
		return nil
	}
	// a datagram with an Initial packet of a client, or an ack-eliciting one of a server, is
	// 1200 bytes (RFC 9000 section 14.1): the last packet has PADDING
	pad := 0
	for _, p := range pkts {
		if p.sp == spaceInitial && (c.isClient || p.eliciting) {
			pad = max(0, min(maxDatagram, room)-used)
		}
	}
	var d []byte
	now := time.Now()
	for i, p := range pkts {
		s := c.spaces[p.sp]
		pn := s.nextPN
		extra := 0
		if i == len(pkts)-1 {
			extra = pad
		}
		pkt, err := c.protectPacket(p.sp, p.payload, extra)
		if err != nil {
			c.closeWith(&transportError{code: errInternal, reason: err.Error()})
			return nil
		}
		d = append(d, pkt...)
		if p.eliciting {
			s.sent = append(s.sent, &sentPacket{pn: pn, time: now, size: len(pkt), frames: p.frames})
			c.inFlight += len(pkt)
		}
		if c.isClient && p.sp == spaceHandshake {
			c.discard(spaceInitial) // RFC 9001 section 4.9.1
		}
	}
	return d
}

// frames gives the frames of the next packet of sp, in at most avail bytes.
func (c *Conn) frames(sp space, avail int) (b []byte, frames []retransmittable, eliciting bool) {
	s := c.spaces[sp]
	if s.ackNeeded && len(s.received) > 0 {
		b = appendAck(b, s.received)
		s.ackNeeded = false
	}
	// CRYPTO: what was lost, then what is new
	for len(s.cryptoLost) > 0 && avail-len(b) > cryptoOverhead+16 {
		r := &s.cryptoLost[0]
		n := min(r.length, uint64(avail-len(b)-cryptoOverhead))
		b = appendCrypto(b, r.offset, s.cryptoOut[r.offset:r.offset+n])
		frames = append(frames, retransmittable{kind: retransmitCrypto, offset: r.offset, length: n})
		r.offset += n
		r.length -= n
		if r.length == 0 {
			s.cryptoLost = s.cryptoLost[1:]
		}
		eliciting = true
	}
	for s.cryptoNext < uint64(len(s.cryptoOut)) && avail-len(b) > cryptoOverhead+16 {
		n := min(uint64(len(s.cryptoOut))-s.cryptoNext, uint64(avail-len(b)-cryptoOverhead))
		b = appendCrypto(b, s.cryptoNext, s.cryptoOut[s.cryptoNext:s.cryptoNext+n])
		frames = append(frames, retransmittable{kind: retransmitCrypto, offset: s.cryptoNext, length: n})
		s.cryptoNext += n
		eliciting = true
	}
	if sp == spaceApp && c.handshakeComplete {
		if s.handshakeDone && avail-len(b) > 1 {
			b = appendHandshakeDone(b)
			frames = append(frames, retransmittable{kind: retransmitHandshakeDone})
			s.handshakeDone = false
			eliciting = true
		}
		if c.sendMaxData && avail-len(b) > 9 {
			b = appendMaxData(b, c.maxData)
			frames = append(frames, retransmittable{kind: retransmitMaxData})
			c.sendMaxData = false
			eliciting = true
		}
		for _, st := range c.sortedStreams() {
			if st.sendMaxStreamData && avail-len(b) > 17 {
				b = appendMaxStreamData(b, st.id, st.maxRecv)
				frames = append(frames, retransmittable{kind: retransmitMaxStreamData, stream: st.id})
				st.sendMaxStreamData = false
				eliciting = true
			}
		}
		if c.inFlight < inFlightCap {
			for _, st := range c.sortedStreams() {
				var fs []retransmittable
				b, fs = st.appendData(b, avail)
				if len(fs) > 0 {
					frames = append(frames, fs...)
					eliciting = true
				}
			}
		}
	}
	if s.sendPing && !eliciting {
		b = appendPing(b)
		frames = append(frames, retransmittable{kind: retransmitPing})
		eliciting = true
	}
	s.sendPing = false
	return b, frames, eliciting
}

func (c *Conn) sortedStreams() []*Stream {
	out := make([]*Stream, 0, len(c.streams))
	for _, st := range c.streams {
		out = append(out, st)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].id < out[j].id })
	return out
}
