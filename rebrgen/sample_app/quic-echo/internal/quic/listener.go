package quic

import (
	"context"
	"crypto/tls"
	"net"
	"sync"

	"brgen.sample/quicecho/internal/protect"
)

// Listener accepts connections on a packet connection, which it reads from until Close.
type Listener struct {
	pc     net.PacketConn
	conf   *Config
	mu     sync.Mutex
	conns  map[string]*Conn // by the connection IDs that packets for it have
	accept chan *Conn
	done   chan struct{}
	once   sync.Once
}

// Listen starts accepting connections on pc.
func Listen(pc net.PacketConn, conf *Config) *Listener {
	l := &Listener{pc: pc, conf: conf, conns: map[string]*Conn{}, accept: make(chan *Conn, 16), done: make(chan struct{})}
	go l.readLoop()
	return l
}

// Accept waits for a connection whose handshake is complete.
func (l *Listener) Accept(ctx context.Context) (*Conn, error) {
	select {
	case c := <-l.accept:
		return c, nil
	case <-l.done:
		return nil, net.ErrClosed
	case <-ctx.Done():
		return nil, ctx.Err()
	}
}

// Close stops the listener and closes its connections.
func (l *Listener) Close() error {
	l.once.Do(func() { close(l.done) })
	l.mu.Lock()
	var conns []*Conn
	for _, c := range l.conns {
		conns = append(conns, c)
	}
	l.mu.Unlock()
	for _, c := range conns {
		c.CloseWithError(0, "server closing")
	}
	return l.pc.Close()
}

func (l *Listener) readLoop() {
	buf := make([]byte, 65536)
	for {
		n, addr, err := l.pc.ReadFrom(buf)
		if err != nil {
			l.once.Do(func() { close(l.done) })
			return
		}
		d := append([]byte(nil), buf[:n]...)
		hs, _ := parseDatagram(d)
		if len(hs) == 0 {
			continue
		}
		l.mu.Lock()
		c := l.conns[string(hs[0].dcid)]
		if c == nil && hs[0].typ == typeInitial && n >= maxDatagram && len(hs[0].dcid) >= 8 {
			c = l.newConn(addr, hs[0])
		}
		l.mu.Unlock()
		if c == nil {
			continue
		}
		select {
		case c.in <- d:
		default:
		}
	}
}

// newConn is a connection for the first Initial packet of a client.
func (l *Listener) newConn(addr net.Addr, first header) *Conn {
	c := newConn(false, l.pc, addr, l.conf)
	c.originalDCID = append([]byte(nil), first.dcid...)
	c.peerCID = append([]byte(nil), first.scid...)
	c.peerCIDKnown = true
	client, server := protect.InitialKeys(c.originalDCID)
	c.spaces[spaceInitial].send, c.spaces[spaceInitial].recv = server, client
	c.local.originalDCID = c.originalDCID
	c.tls = tls.QUICServer(&tls.QUICConfig{TLSConfig: l.conf.TLS})
	c.tls.SetTransportParameters(c.local.marshal())
	if err := c.tls.Start(context.Background()); err != nil {
		c.logf("TLS: %v", err)
		return nil
	}
	keys := []string{string(c.originalDCID), string(c.localCID)}
	for _, k := range keys {
		l.conns[k] = c
	}
	c.onEnd = func() {
		l.mu.Lock()
		for _, k := range keys {
			if l.conns[k] == c {
				delete(l.conns, k)
			}
		}
		l.mu.Unlock()
	}
	go c.run()
	go func() {
		select {
		case <-c.established:
			select {
			case l.accept <- c:
			case <-c.done:
			}
		case <-c.done:
		}
	}()
	return c
}
