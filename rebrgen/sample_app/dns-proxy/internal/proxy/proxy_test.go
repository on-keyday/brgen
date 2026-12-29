package proxy

import (
	"bytes"
	"encoding/binary"
	"net"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"brgen.sample/dnsproxy/internal/cache"
	"brgen.sample/dnsproxy/internal/dnswire"
	"brgen.sample/dnsproxy/internal/zone"
)

const testZone = `
$ORIGIN home.test.
@     3600 IN SOA ns1 admin 1 3600 600 86400 60
www   300  IN A   127.0.0.10
alias 300  IN CNAME www
odd   300  IN TYPE65280 \# 4 deadbeef
`

func query(t testing.TB, name string, typ uint16, edns int) []byte {
	t.Helper()
	n, err := dnswire.ParseName(name)
	if err != nil {
		t.Fatal(err)
	}
	var m dnswire.Msg
	m.Header.Id = 0x1234
	m.Header.SetRecursionDesired(true)
	m.Questions = []dnswire.Question{{Name: n, Type: typ, Class: dnswire.ClassIN}}
	if edns > 0 {
		m.Additionals = []dnswire.RR{{Type: dnswire.TypeOPT, Class: uint16(edns)}}
	}
	b, err := dnswire.Pack(&m)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func mustParse(t testing.TB, b []byte) *dnswire.Msg {
	t.Helper()
	m, err := dnswire.Parse(b)
	if err != nil {
		t.Fatalf("parse %x: %v", b, err)
	}
	return m
}

func zoneServer(t testing.TB) *Server {
	z, err := zone.Load(strings.NewReader(testZone), "test.zone")
	if err != nil {
		t.Fatal(err)
	}
	return New(Config{Zone: z})
}

func TestZone(t *testing.T) {
	s := zoneServer(t)
	r := mustParse(t, s.Handle(query(t, "alias.home.test.", dnswire.TypeA, 0), false))
	if !r.Header.Authoritative() || r.Header.Id != 0x1234 || len(r.Answers) != 2 {
		t.Fatalf("bad answer: %+v", r)
	}
	if got := dnswire.DataString(r.Raw, &r.Answers[0]); got != "www.home.test." {
		t.Errorf("cname: %s", got)
	}
	if got := dnswire.DataString(r.Raw, &r.Answers[1]); got != "127.0.0.10" {
		t.Errorf("a: %s", got)
	}
	r = mustParse(t, s.Handle(query(t, "ODD.home.test.", 65280, 0), false))
	if len(r.Answers) != 1 || !bytes.Equal(r.Answers[0].Data, []byte{0xde, 0xad, 0xbe, 0xef}) {
		t.Fatalf("unknown type: %+v", r.Answers)
	}
	// the owner name is written as the question wrote it, and compressed to it
	if r.Answers[0].Name.String() != "ODD.home.test." {
		t.Errorf("owner %s", r.Answers[0].Name)
	}
	r = mustParse(t, s.Handle(query(t, "none.home.test.", dnswire.TypeA, 0), false))
	if r.Header.ReturnCode() != 3 || len(r.Authorities) != 1 {
		t.Fatalf("nxdomain: %+v", r)
	}
	// no upstream: other names are refused
	r = mustParse(t, s.Handle(query(t, "example.org.", dnswire.TypeA, 1232), false))
	if r.Header.ReturnCode() != 5 || r.OPT() == nil {
		t.Fatalf("refused: %+v", r)
	}
}

// fakeUpstream answers with responses written byte by byte, with compression pointers
// in the record data, as a real server does.
type fakeUpstream struct {
	addr     string
	udp      net.PacketConn
	tcp      net.Listener
	count    atomic.Int32
	tcpCount atomic.Int32
	answer   func(q []byte, tcp bool) []byte
	wg       sync.WaitGroup
}

func startUpstream(t *testing.T, answer func(q []byte, tcp bool) []byte) *fakeUpstream {
	u := &fakeUpstream{answer: answer}
	var err error
	if u.udp, err = net.ListenPacket("udp", "127.0.0.1:0"); err != nil {
		t.Fatal(err)
	}
	if u.tcp, err = net.Listen("tcp", u.udp.LocalAddr().String()); err != nil {
		t.Fatal(err)
	}
	u.addr = u.udp.LocalAddr().String()
	u.wg.Add(2)
	go func() {
		defer u.wg.Done()
		buf := make([]byte, 65535)
		for {
			n, from, err := u.udp.ReadFrom(buf)
			if err != nil {
				return
			}
			u.count.Add(1)
			if r := u.answer(buf[:n], false); r != nil {
				u.udp.WriteTo(r, from)
			}
		}
	}()
	go func() {
		defer u.wg.Done()
		for {
			c, err := u.tcp.Accept()
			if err != nil {
				return
			}
			q, err := ReadTCP(c)
			if err == nil {
				u.count.Add(1)
				u.tcpCount.Add(1)
				if r := u.answer(q, true); r != nil {
					WriteTCP(c, r)
				}
			}
			c.Close()
		}
	}()
	t.Cleanup(func() { u.udp.Close(); u.tcp.Close(); u.wg.Wait() })
	return u
}

// upstreamAnswer is the response to fwd.example. A:
//
//	fwd.example.     100 CNAME www.example.   (data: "www" + pointer to "example.")
//	www.example.     200 A     192.0.2.1      (owner: pointer into the CNAME data)
//	fwd.example.     300 TYPE65400 01 02 03   (a type the proxy does not know)
//
// with extra TXT records to make it longer than 512 octets when big is set.
func upstreamAnswer(q []byte, big bool) []byte {
	qm, err := dnswire.Parse(q)
	if err != nil || len(qm.Questions) != 1 {
		return nil
	}
	qend := dnswire.HeaderLen
	for _, l := range qm.Questions[0].Name {
		qend += 1 + len(l)
	}
	qend += 1 + 4
	b := append([]byte(nil), q[:qend]...)
	b[2] |= 0x80 // response
	b[3] = 0x80  // recursion available
	ans := 3
	if big {
		ans += 12
	}
	binary.BigEndian.PutUint16(b[6:], uint16(ans))
	binary.BigEndian.PutUint16(b[8:], 0)
	binary.BigEndian.PutUint16(b[10:], 0)
	rr := func(name []byte, typ uint16, ttl uint32, data []byte) int {
		b = append(b, name...)
		b = binary.BigEndian.AppendUint16(b, typ)
		b = binary.BigEndian.AppendUint16(b, 1)
		b = binary.BigEndian.AppendUint32(b, ttl)
		b = binary.BigEndian.AppendUint16(b, uint16(len(data)))
		start := len(b)
		b = append(b, data...)
		return start
	}
	// "example." of the question is at 12 + 1 + 3
	cdata := rr([]byte{0xc0, 12}, dnswire.TypeCNAME, 100, []byte{3, 'w', 'w', 'w', 0xc0, 16})
	rr([]byte{0xc0 | byte(cdata>>8), byte(cdata)}, dnswire.TypeA, 200, []byte{192, 0, 2, 1})
	rr([]byte{0xc0, 12}, 65400, 300, []byte{1, 2, 3})
	if big {
		for i := 0; i < 12; i++ {
			rr([]byte{0xc0, 12}, dnswire.TypeTXT, 400, append([]byte{40}, bytes.Repeat([]byte{'a' + byte(i)}, 40)...))
		}
	}
	return b
}

func TestForwardAndCache(t *testing.T) {
	up := startUpstream(t, func(q []byte, tcp bool) []byte { return upstreamAnswer(q, false) })
	c := cache.New(100)
	now := time.Unix(1000, 0)
	c.SetClock(func() time.Time { return now })
	s := New(Config{Upstream: up.addr, Cache: c, Timeout: time.Second})
	q := query(t, "fwd.example.", dnswire.TypeA, 0)
	r1 := s.Handle(q, false)
	m := mustParse(t, r1)
	if m.Header.Id != 0x1234 || len(m.Answers) != 3 {
		t.Fatalf("forwarded: %+v", m)
	}
	if got := dnswire.DataString(m.Raw, &m.Answers[0]); got != "www.example." {
		t.Errorf("cname through pointer: %s", got)
	}
	if m.Answers[1].Name.String() != "www.example." {
		t.Errorf("owner through pointer into data: %s", m.Answers[1].Name)
	}
	if m.Answers[2].Type != 65400 || !bytes.Equal(m.Answers[2].Data, []byte{1, 2, 3}) {
		t.Errorf("unknown type not passed: %+v", m.Answers[2])
	}
	// from the cache, 30 seconds later: TTLs lowered, the rest as it was
	now = now.Add(30 * time.Second)
	q2 := append([]byte(nil), q...)
	q2[0], q2[1] = 0xab, 0xcd
	r2 := s.Handle(q2, false)
	if up.count.Load() != 1 {
		t.Fatalf("upstream asked %d times", up.count.Load())
	}
	m2 := mustParse(t, r2)
	if m2.Header.Id != 0xabcd {
		t.Errorf("id %x", m2.Header.Id)
	}
	for i, want := range []uint32{70, 170, 270} {
		if m2.Answers[i].TTL != want {
			t.Errorf("answer %d ttl %d want %d", i, m2.Answers[i].TTL, want)
		}
	}
	if len(r1) != len(r2) || !bytes.Equal(r1[12:20], r2[12:20]) {
		t.Errorf("cached response changed shape")
	}
	if got := dnswire.DataString(m2.Raw, &m2.Answers[0]); got != "www.example." {
		t.Errorf("cached cname: %s", got)
	}
	// 100 seconds after: the smallest TTL ran out, asked again
	now = now.Add(70 * time.Second)
	s.Handle(q, false)
	if up.count.Load() != 2 {
		t.Fatalf("upstream asked %d times after expiry", up.count.Load())
	}
}

func TestTruncation(t *testing.T) {
	// the upstream truncates over UDP like a real server: the proxy asks it over TCP
	up := startUpstream(t, func(q []byte, tcp bool) []byte {
		r := upstreamAnswer(q, true)
		if !tcp && len(r) > 512 {
			r = upstreamAnswer(q, false)
			binary.BigEndian.PutUint16(r[6:], 0)
			r = r[:len(q)]
			r[2] |= 0x02 // TC
		}
		return r
	})
	s := New(Config{Upstream: up.addr, Cache: cache.New(10), Timeout: time.Second})
	r := mustParse(t, s.Handle(query(t, "fwd.example.", dnswire.TypeA, 0), false))
	if !r.Header.Truncated() || len(r.Answers) != 0 {
		t.Fatalf("udp answer not truncated: %+v", r.Header)
	}
	if up.tcpCount.Load() != 1 {
		t.Errorf("upstream not asked over tcp: %d", up.tcpCount.Load())
	}
	// the client asks again over TCP: the whole answer, from the cache
	r = mustParse(t, s.Handle(query(t, "fwd.example.", dnswire.TypeA, 0), true))
	if r.Header.Truncated() || len(r.Answers) != 15 {
		t.Fatalf("tcp answer: %+v %d", r.Header, len(r.Answers))
	}
	if up.count.Load() != 2 {
		t.Errorf("upstream asked %d times", up.count.Load())
	}
	// EDNS 4096: the whole answer fits in UDP
	r = mustParse(t, s.Handle(query(t, "fwd.example.", dnswire.TypeA, 4096), false))
	if r.Header.Truncated() {
		t.Fatalf("edns answer truncated")
	}
}

func TestBadQueries(t *testing.T) {
	s := zoneServer(t)
	good := query(t, "www.home.test.", dnswire.TypeA, 1232)
	// every prefix of a good query: FORMERR or no answer, never a crash
	for i := 0; i < len(good); i++ {
		r := s.Handle(good[:i], false)
		if r == nil {
			continue
		}
		m := mustParse(t, r)
		if m.Header.ReturnCode() != 1 {
			t.Errorf("prefix %d: rcode %v", i, m.Header.ReturnCode())
		}
	}
	// a name that points to itself
	loop := append([]byte(nil), good[:12]...)
	loop = append(loop, 0xc0, 12, 0, 1, 0, 1)
	binary.BigEndian.PutUint16(loop[4:], 1)
	binary.BigEndian.PutUint16(loop[10:], 0)
	if r := s.Handle(loop, false); r == nil || mustParse(t, r).Header.ReturnCode() != 1 {
		t.Errorf("pointer loop: %x", r)
	}
	// a response is not answered
	resp := s.Handle(good, false)
	if s.Handle(resp, false) != nil {
		t.Errorf("answered a response")
	}
}

func TestServeUDPAndTCP(t *testing.T) {
	s := zoneServer(t)
	addr, err := s.Listen("127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	q := query(t, "www.home.test.", dnswire.TypeA, 0)
	c, err := net.Dial("udp", addr)
	if err != nil {
		t.Fatal(err)
	}
	c.SetDeadline(time.Now().Add(2 * time.Second))
	c.Write(q)
	buf := make([]byte, 1500)
	n, err := c.Read(buf)
	c.Close()
	if err != nil || len(mustParse(t, buf[:n]).Answers) != 1 {
		t.Fatalf("udp: %v", err)
	}
	tc, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	tc.SetDeadline(time.Now().Add(2 * time.Second))
	// two queries on one connection
	for i := 0; i < 2; i++ {
		WriteTCP(tc, q)
		r, err := ReadTCP(tc)
		if err != nil || len(mustParse(t, r).Answers) != 1 {
			t.Fatalf("tcp %d: %v", i, err)
		}
	}
	// a length with fewer octets after it, then nothing: the server must not hang on Close
	tc.Write([]byte{0, 100, 1, 2, 3})
	tc.Close()
}

func FuzzHandle(f *testing.F) {
	s := zoneServer(f)
	f.Add(query(f, "www.home.test.", dnswire.TypeA, 0))
	f.Add(query(f, "alias.home.test.", dnswire.TypeANY, 4096))
	f.Add(upstreamAnswer(query(f, "fwd.example.", dnswire.TypeA, 0), true))
	f.Fuzz(func(t *testing.T, b []byte) {
		r := s.Handle(b, false)
		if r != nil {
			if _, err := dnswire.Parse(r); err != nil {
				t.Fatalf("answer does not parse: %v", err)
			}
			if len(r) > 512 && noEDNS(b) {
				t.Fatalf("answer of %d octets over UDP without EDNS", len(r))
			}
		}
		// the cache and TTL rewrite take any message that parses
		if m, err := dnswire.Parse(b); err == nil {
			c := append([]byte(nil), b...)
			if err := dnswire.RewriteTTLs(c, func(u uint32) uint32 { return u / 2 }); err != nil {
				t.Fatalf("rewrite of a message that parses: %v", err)
			}
			if len(m.Questions) > 0 {
				dnswire.Pack(m)
			}
		}
	})
}

// noEDNS says the query has no OPT record (or does not parse): its answer must fit 512 octets.
func noEDNS(b []byte) bool {
	m, err := dnswire.Parse(b)
	return err != nil || m.OPT() == nil
}
