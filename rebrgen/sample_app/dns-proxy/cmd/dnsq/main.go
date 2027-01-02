// dnsq sends one query and prints the response.
//
//	dnsq [-s 127.0.0.1:5353] [-tcp] [-edns 1232] [-no-rd] name [type]
//
// Over UDP, a truncated response (TC) is asked again over TCP unless -no-retry.
package main

import (
	"flag"
	"fmt"
	"net"
	"os"
	"time"

	"brgen.sample/dnsproxy/internal/dnswire"
	"brgen.sample/dnsproxy/internal/proxy"
)

func main() {
	server := flag.String("s", "127.0.0.1:5353", "server host:port")
	useTCP := flag.Bool("tcp", false, "use TCP")
	edns := flag.Int("edns", 0, "EDNS UDP size to send (0: no EDNS)")
	noRD := flag.Bool("no-rd", false, "do not set recursion desired")
	noRetry := flag.Bool("no-retry", false, "do not ask again over TCP when the answer is truncated")
	timeout := flag.Duration("timeout", 3*time.Second, "timeout")
	flag.Parse()
	if flag.NArg() < 1 || flag.NArg() > 2 {
		fmt.Fprintln(os.Stderr, "usage: dnsq [flags] name [type]")
		os.Exit(2)
	}
	name, err := dnswire.ParseName(flag.Arg(0))
	if err != nil {
		fail(err)
	}
	typ := uint16(dnswire.TypeA)
	if flag.NArg() == 2 {
		if typ, err = dnswire.ParseType(flag.Arg(1)); err != nil {
			fail(err)
		}
	}
	var m dnswire.Msg
	m.Header.Id = uint16(time.Now().UnixNano())
	m.Header.SetRecursionDesired(!*noRD)
	m.Questions = []dnswire.Question{{Name: name, Type: typ, Class: dnswire.ClassIN}}
	if *edns > 0 {
		m.Additionals = []dnswire.RR{{Name: dnswire.Name{}, Type: dnswire.TypeOPT, Class: uint16(*edns)}}
	}
	query, err := dnswire.Pack(&m)
	if err != nil {
		fail(err)
	}
	resp, err := exchange(*server, query, *useTCP, *timeout)
	if err != nil {
		fail(err)
	}
	r, err := dnswire.Parse(resp)
	if err != nil {
		fail(fmt.Errorf("response: %w", err))
	}
	if r.Header.Truncated() && !*useTCP && !*noRetry {
		fmt.Printf(";; truncated (%d octets), asking again over TCP\n", len(resp))
		if resp, err = exchange(*server, query, true, *timeout); err != nil {
			fail(err)
		}
		if r, err = dnswire.Parse(resp); err != nil {
			fail(fmt.Errorf("response: %w", err))
		}
	}
	print(r, len(resp))
}

func exchange(server string, query []byte, tcp bool, timeout time.Duration) ([]byte, error) {
	network := "udp"
	if tcp {
		network = "tcp"
	}
	c, err := net.DialTimeout(network, server, timeout)
	if err != nil {
		return nil, err
	}
	defer c.Close()
	c.SetDeadline(time.Now().Add(timeout))
	if tcp {
		if err := proxy.WriteTCP(c, query); err != nil {
			return nil, err
		}
		return proxy.ReadTCP(c)
	}
	if _, err := c.Write(query); err != nil {
		return nil, err
	}
	buf := make([]byte, 65535)
	n, err := c.Read(buf)
	if err != nil {
		return nil, err
	}
	return buf[:n], nil
}

func print(r *dnswire.Msg, size int) {
	h := &r.Header
	flags := ""
	for _, f := range []struct {
		on   bool
		name string
	}{{h.Response(), "qr"}, {h.Authoritative(), "aa"}, {h.Truncated(), "tc"}, {h.RecursionDesired(), "rd"}, {h.RecursionAvailable(), "ra"}} {
		if f.on {
			flags += " " + f.name
		}
	}
	fmt.Printf(";; id %d, %s, %s, flags:%s, %d octets\n", h.Id, h.Opcode(), h.ReturnCode(), flags, size)
	if opt := r.OPT(); opt != nil {
		fmt.Printf(";; EDNS udp size %d\n", opt.Class)
	}
	for _, q := range r.Questions {
		fmt.Printf(";%s\t\t%s\n", q.Name, dnswire.TypeName(q.Type))
	}
	for _, sec := range []struct {
		name string
		rrs  []dnswire.RR
	}{{"ANSWER", r.Answers}, {"AUTHORITY", r.Authorities}, {"ADDITIONAL", r.Additionals}} {
		if len(sec.rrs) == 0 {
			continue
		}
		fmt.Printf(";; %s\n", sec.name)
		for i := range sec.rrs {
			rr := &sec.rrs[i]
			if rr.Type == dnswire.TypeOPT {
				continue
			}
			fmt.Printf("%s\t%d\t%s\t%s\n", rr.Name, rr.TTL, dnswire.TypeName(rr.Type), dnswire.DataString(r.Raw, rr))
		}
	}
}

func fail(err error) {
	fmt.Fprintln(os.Stderr, "dnsq:", err)
	os.Exit(1)
}
