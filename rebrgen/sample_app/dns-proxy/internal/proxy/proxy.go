// Package proxy answers DNS queries: from the zone file, from the cache, or by asking
// the upstream server, over UDP and TCP.
package proxy

import (
	"crypto/rand"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"sync"
	"time"

	"brgen.sample/dnsproxy/internal/cache"
	"brgen.sample/dnsproxy/internal/dnsmsg"
	"brgen.sample/dnsproxy/internal/dnswire"
	"brgen.sample/dnsproxy/internal/zone"
)

// OurUDPSize is the EDNS UDP size the proxy says it takes.
const OurUDPSize = 1232

type Config struct {
	Zone     *zone.Zone   // may be nil
	Cache    *cache.Cache // may be nil
	Upstream string       // host:port; empty: answer only from the zone
	Timeout  time.Duration
	Logger   *log.Logger // may be nil
}

type Server struct {
	cfg Config

	mu        sync.Mutex
	udp       net.PacketConn
	tcp       net.Listener
	conns     map[net.Conn]struct{}
	wg        sync.WaitGroup
	closed    bool
	Forwarded int // queries sent upstream (for tests)
}

func New(cfg Config) *Server {
	if cfg.Timeout == 0 {
		cfg.Timeout = 2 * time.Second
	}
	return &Server{cfg: cfg, conns: map[net.Conn]struct{}{}}
}

func (s *Server) logf(format string, a ...any) {
	if s.cfg.Logger != nil {
		s.cfg.Logger.Printf(format, a...)
	}
}

// reply is a response to query with only its header and question: code is the return code.
func reply(q *dnswire.Msg, code dnsmsg.DNSReturnCode) []byte {
	var m dnswire.Msg
	m.Header.Id = q.Header.Id
	m.Header.SetResponse(true)
	m.Header.SetOpcode(q.Header.Opcode())
	m.Header.SetRecursionDesired(q.Header.RecursionDesired())
	m.Header.SetRecursionAvailable(true)
	m.Header.SetReturnCode(code)
	m.Questions = q.Questions
	if opt := q.OPT(); opt != nil {
		m.Additionals = []dnswire.RR{ourOPT()}
	}
	b, err := dnswire.Pack(&m)
	if err != nil {
		return nil
	}
	return b
}

func ourOPT() dnswire.RR {
	return dnswire.RR{Name: dnswire.Name{}, Type: dnswire.TypeOPT, Class: OurUDPSize}
}

// formErr is the FORMERR response to a query that does not decode: its header only
// (when the header itself decodes), or nil.
func formErr(query []byte) []byte {
	var h dnsmsg.DNSHeader
	off := 0
	if err := h.DecodeSlice(query, &off); err != nil || h.Response() {
		return nil
	}
	var r dnsmsg.DNSHeader
	r.Id = h.Id
	r.SetResponse(true)
	r.SetOpcode(h.Opcode())
	r.SetReturnCode(dnsmsg.DNSReturnCode_FORMERR)
	b, err := r.Append(nil)
	if err != nil {
		return nil
	}
	return b
}

// Handle answers one query. tcp says the query came over TCP (no size limit but
// 65535). nil means no answer (the query was a response, or not DNS at all).
func (s *Server) Handle(query []byte, tcp bool) []byte {
	q, err := dnswire.Parse(query)
	if err != nil {
		s.logf("bad query: %v", err)
		return formErr(query)
	}
	if q.Header.Response() {
		return nil
	}
	if q.Header.Opcode() != dnsmsg.DNSOpCode_QUERY {
		return reply(q, dnsmsg.DNSReturnCode_NOTIMP)
	}
	if len(q.Questions) != 1 {
		return reply(q, dnsmsg.DNSReturnCode_FORMERR)
	}
	limit := 65535
	if !tcp {
		// the size the client takes, but not above ours (a larger datagram may be fragmented)
		limit = min(q.UDPSize(), OurUDPSize)
	}
	question := q.Questions[0]
	if s.cfg.Zone != nil {
		if res := s.cfg.Zone.Lookup(question); res.Authoritative {
			return fit(s.fromZone(q, res), limit)
		}
	}
	if s.cfg.Cache != nil {
		if resp := s.cfg.Cache.Get(question, q.Header.Id); resp != nil {
			return fit(resp, limit)
		}
	}
	if s.cfg.Upstream == "" {
		return reply(q, dnsmsg.DNSReturnCode_REFUSED)
	}
	resp, m, err := s.forward(query, question, tcp)
	if err != nil {
		s.logf("upstream %s: %v", s.cfg.Upstream, err)
		return reply(q, dnsmsg.DNSReturnCode_SERVFAIL)
	}
	if s.cfg.Cache != nil {
		s.cfg.Cache.Put(question, resp, m)
	}
	if err := dnswire.SetID(resp, q.Header.Id); err != nil {
		return reply(q, dnsmsg.DNSReturnCode_SERVFAIL)
	}
	return fit(resp, limit)
}

func (s *Server) fromZone(q *dnswire.Msg, res zone.Result) []byte {
	var m dnswire.Msg
	m.Header.Id = q.Header.Id
	m.Header.SetResponse(true)
	m.Header.SetAuthoritative(true)
	m.Header.SetRecursionDesired(q.Header.RecursionDesired())
	m.Header.SetRecursionAvailable(true)
	if res.NXDomain {
		m.Header.SetReturnCode(dnsmsg.DNSReturnCode_NXDOMAIN)
	}
	m.Questions = q.Questions
	m.Answers = res.Answers
	m.Authorities = res.Authorities
	if q.OPT() != nil {
		m.Additionals = []dnswire.RR{ourOPT()}
	}
	b, err := dnswire.Pack(&m)
	if err != nil {
		s.logf("pack zone answer: %v", err)
		return reply(q, dnsmsg.DNSReturnCode_SERVFAIL)
	}
	return b
}

// fit gives resp if it is at most limit octets, else the same response with no records
// but OPT and the TC bit, which tells the client to ask again over TCP.
func fit(resp []byte, limit int) []byte {
	if len(resp) <= limit {
		return resp
	}
	m, err := dnswire.Parse(resp)
	if err != nil {
		return nil
	}
	t := dnswire.Msg{Header: m.Header, Questions: m.Questions}
	t.Header.SetTruncated(true)
	if opt := m.OPT(); opt != nil {
		t.Additionals = []dnswire.RR{*opt}
	}
	b, err := dnswire.Pack(&t)
	if err != nil || len(b) > limit {
		return nil
	}
	return b
}

func randomID() uint16 {
	var b [2]byte
	if _, err := rand.Read(b[:]); err != nil {
		return uint16(time.Now().UnixNano())
	}
	return binary.BigEndian.Uint16(b[:])
}

// forward asks the upstream server, over UDP first unless the client used TCP, and over
// TCP when the UDP answer is truncated. The response comes with the ID of the query.
func (s *Server) forward(query []byte, question dnswire.Question, tcp bool) ([]byte, *dnswire.Msg, error) {
	s.mu.Lock()
	s.Forwarded++
	s.mu.Unlock()
	out := append([]byte(nil), query...)
	id := randomID()
	if err := dnswire.SetID(out, id); err != nil {
		return nil, nil, err
	}
	var resp []byte
	var err error
	if !tcp {
		resp, err = exchangeUDP(s.cfg.Upstream, out, s.cfg.Timeout)
		if err == nil && len(resp) >= dnswire.HeaderLen {
			var h dnsmsg.DNSHeader
			off := 0
			if h.DecodeSlice(resp, &off) == nil && h.Truncated() {
				tcp = true
			}
		}
	}
	if tcp {
		resp, err = exchangeTCP(s.cfg.Upstream, out, s.cfg.Timeout)
	}
	if err != nil {
		return nil, nil, err
	}
	m, err := dnswire.Parse(resp)
	if err != nil {
		return nil, nil, fmt.Errorf("response: %w", err)
	}
	if m.Header.Id != id || !m.Header.Response() {
		return nil, nil, errors.New("response with another ID")
	}
	if len(m.Questions) != 1 || !m.Questions[0].Name.Equal(question.Name) || m.Questions[0].Type != question.Type {
		return nil, nil, errors.New("response to another question")
	}
	return resp, m, nil
}

func exchangeUDP(addr string, msg []byte, timeout time.Duration) ([]byte, error) {
	c, err := net.Dial("udp", addr)
	if err != nil {
		return nil, err
	}
	defer c.Close()
	c.SetDeadline(time.Now().Add(timeout))
	if _, err := c.Write(msg); err != nil {
		return nil, err
	}
	buf := make([]byte, 65535)
	n, err := c.Read(buf)
	if err != nil {
		return nil, err
	}
	return buf[:n], nil
}

func exchangeTCP(addr string, msg []byte, timeout time.Duration) ([]byte, error) {
	c, err := net.DialTimeout("tcp", addr, timeout)
	if err != nil {
		return nil, err
	}
	defer c.Close()
	c.SetDeadline(time.Now().Add(timeout))
	if err := WriteTCP(c, msg); err != nil {
		return nil, err
	}
	return ReadTCP(c)
}

// ReadTCP reads one message with its 2 octet length.
func ReadTCP(r io.Reader) ([]byte, error) {
	var l [2]byte
	if _, err := io.ReadFull(r, l[:]); err != nil {
		return nil, err
	}
	buf := make([]byte, binary.BigEndian.Uint16(l[:]))
	if _, err := io.ReadFull(r, buf); err != nil {
		return nil, err
	}
	return buf, nil
}

func WriteTCP(w io.Writer, msg []byte) error {
	if len(msg) > 0xffff {
		return errors.New("message longer than 65535 octets")
	}
	b := binary.BigEndian.AppendUint16(make([]byte, 0, 2+len(msg)), uint16(len(msg)))
	_, err := w.Write(append(b, msg...))
	return err
}

// Listen starts serving on addr (UDP and TCP on the same address; port 0 picks one
// port free for both). It returns the address it listens on.
func (s *Server) Listen(addr string) (string, error) {
	for try := 0; ; try++ {
		udp, err := net.ListenPacket("udp", addr)
		if err != nil {
			return "", err
		}
		tcp, err := net.Listen("tcp", udp.LocalAddr().String())
		if err != nil {
			udp.Close()
			if try < 10 {
				continue
			}
			return "", err
		}
		s.mu.Lock()
		s.udp, s.tcp = udp, tcp
		s.mu.Unlock()
		s.wg.Add(2)
		go s.serveUDP(udp)
		go s.serveTCP(tcp)
		return udp.LocalAddr().String(), nil
	}
}

func (s *Server) serveUDP(c net.PacketConn) {
	defer s.wg.Done()
	buf := make([]byte, 65535)
	for {
		n, from, err := c.ReadFrom(buf)
		if err != nil {
			return
		}
		query := append([]byte(nil), buf[:n]...)
		s.wg.Add(1)
		go func() {
			defer s.wg.Done()
			if resp := s.Handle(query, false); resp != nil {
				c.WriteTo(resp, from)
			}
		}()
	}
}

func (s *Server) serveTCP(l net.Listener) {
	defer s.wg.Done()
	for {
		c, err := l.Accept()
		if err != nil {
			return
		}
		s.mu.Lock()
		if s.closed {
			s.mu.Unlock()
			c.Close()
			return
		}
		s.conns[c] = struct{}{}
		s.mu.Unlock()
		s.wg.Add(1)
		go func() {
			defer s.wg.Done()
			defer func() {
				s.mu.Lock()
				delete(s.conns, c)
				s.mu.Unlock()
				c.Close()
			}()
			for {
				c.SetDeadline(time.Now().Add(10 * time.Second))
				query, err := ReadTCP(c)
				if err != nil {
					return
				}
				resp := s.Handle(query, true)
				if resp == nil {
					return
				}
				if err := WriteTCP(c, resp); err != nil {
					return
				}
			}
		}()
	}
}

// Close stops the listeners and the TCP connections and waits for the handlers.
func (s *Server) Close() {
	s.mu.Lock()
	s.closed = true
	if s.udp != nil {
		s.udp.Close()
	}
	if s.tcp != nil {
		s.tcp.Close()
	}
	for c := range s.conns {
		c.Close()
	}
	s.mu.Unlock()
	s.wg.Wait()
}
