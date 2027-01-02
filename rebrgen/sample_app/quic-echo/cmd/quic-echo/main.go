// quic-echo is an echo server and client over QUIC v1 on 127.0.0.1.
//
//	quic-echo server [-addr 127.0.0.1:4433] [-cert server.pem]
//	quic-echo client [-addr 127.0.0.1:4433] [-ca server.pem] [-streams N] [-size BYTES] [message...]
//
// The server makes a self-signed certificate and writes it to -cert; the client trusts the one
// in -ca. Each stream of the client is echoed back by the server; the client checks it.
package main

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/tls"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"os"
	"os/signal"
	"sync"
	"time"

	"brgen.sample/quicecho/internal/certs"
	"brgen.sample/quicecho/internal/lossy"
	"brgen.sample/quicecho/internal/quic"
)

const alpn = "quic-echo"

func usage() {
	fmt.Fprintln(os.Stderr, "usage: quic-echo server|client [flags]; quic-echo server -h or client -h for the flags")
	os.Exit(2)
}

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	var err error
	switch os.Args[1] {
	case "server":
		err = server(os.Args[2:])
	case "client":
		err = client(os.Args[2:])
	case "-h", "-help", "--help":
		fmt.Println("usage: quic-echo server|client [flags]")
		return
	default:
		usage()
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, "quic-echo:", err)
		os.Exit(1)
	}
}

// listenLoopback listens on addr, which must be on 127.0.0.1.
func listenLoopback(addr string) (net.PacketConn, error) {
	a, err := net.ResolveUDPAddr("udp", addr)
	if err != nil {
		return nil, err
	}
	if !a.IP.Equal(net.IPv4(127, 0, 0, 1)) {
		return nil, fmt.Errorf("%s: this sample listens on 127.0.0.1 only", addr)
	}
	return net.ListenUDP("udp", a)
}

type badPath struct {
	rates lossy.Rates
	seed  int64
}

func (b *badPath) flags(fs *flag.FlagSet) {
	fs.Float64Var(&b.rates.Drop, "drop", 0, "the share of the datagrams sent that are dropped (a test of the bad path)")
	fs.Float64Var(&b.rates.Reorder, "reorder", 0, "the share held back after the next one")
	fs.Float64Var(&b.rates.Corrupt, "corrupt", 0, "the share with a bit flipped")
	fs.Int64Var(&b.seed, "seed", 1, "the seed of -drop, -reorder and -corrupt")
}

func (b *badPath) wrap(pc net.PacketConn) net.PacketConn {
	if b.rates == (lossy.Rates{}) {
		return pc
	}
	return lossy.New(pc, b.rates, b.seed)
}

func server(args []string) error {
	fs := flag.NewFlagSet("server", flag.ExitOnError)
	addr := fs.String("addr", "127.0.0.1:4433", "the address to listen on (127.0.0.1 only)")
	certOut := fs.String("cert", "server.pem", "where to write the certificate (PEM) for the client")
	duration := fs.Duration("duration", 0, "stop after this long (0: on an interrupt)")
	verbose := fs.Bool("v", false, "log the connections")
	var bad badPath
	bad.flags(fs)
	fs.Parse(args)

	cert, pemData, err := certs.New()
	if err != nil {
		return err
	}
	if err := os.WriteFile(*certOut, pemData, 0o644); err != nil {
		return err
	}
	pc, err := listenLoopback(*addr)
	if err != nil {
		return err
	}
	conf := &quic.Config{TLS: &tls.Config{Certificates: []tls.Certificate{cert}, NextProtos: []string{alpn}}}
	if *verbose {
		conf.Logf = log.Printf
	}
	l := quic.Listen(bad.wrap(pc), conf)
	defer l.Close()
	log.Printf("listening on %s (certificate in %s)", pc.LocalAddr(), *certOut)

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt)
	defer stop()
	if *duration > 0 {
		var cancel context.CancelFunc
		ctx, cancel = context.WithTimeout(ctx, *duration)
		defer cancel()
	}
	for {
		c, err := l.Accept(ctx)
		if err != nil {
			if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
				return nil
			}
			return err
		}
		go serve(ctx, c)
	}
}

func serve(ctx context.Context, c *quic.Conn) {
	for {
		st, err := c.AcceptStream(ctx)
		if err != nil {
			return
		}
		go func() {
			n, err := io.Copy(st, st)
			st.Close()
			if err != nil {
				log.Printf("stream %d: %v", st.ID(), err)
				return
			}
			log.Printf("stream %d: %d bytes echoed", st.ID(), n)
		}()
	}
}

func client(args []string) error {
	fs := flag.NewFlagSet("client", flag.ExitOnError)
	addr := fs.String("addr", "127.0.0.1:4433", "the address of the server")
	ca := fs.String("ca", "server.pem", "the certificate of the server (PEM)")
	streams := fs.Int("streams", 1, "the number of streams, each echoed")
	size := fs.Int("size", 0, "send this many random bytes on each stream in place of the message")
	timeout := fs.Duration("timeout", 30*time.Second, "give up after this long")
	verbose := fs.Bool("v", false, "log the connection")
	var bad badPath
	bad.flags(fs)
	fs.Parse(args)

	pemData, err := os.ReadFile(*ca)
	if err != nil {
		return err
	}
	peer, err := net.ResolveUDPAddr("udp", *addr)
	if err != nil {
		return err
	}
	pc, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return err
	}
	defer pc.Close()
	conf := &quic.Config{TLS: &tls.Config{RootCAs: certs.Pool(pemData), ServerName: certs.ServerName, NextProtos: []string{alpn}}}
	if *verbose {
		conf.Logf = log.Printf
	}
	ctx, cancel := context.WithTimeout(context.Background(), *timeout)
	defer cancel()
	c, err := quic.Dial(ctx, bad.wrap(pc), peer, conf)
	if err != nil {
		return fmt.Errorf("dial %s: %w", *addr, err)
	}
	defer c.Close()

	message := []byte(joinArgs(fs.Args()))
	var wg sync.WaitGroup
	errs := make([]error, *streams)
	for i := range *streams {
		st, err := c.OpenStream()
		if err != nil {
			return err
		}
		data := message
		if *size > 0 {
			data = make([]byte, *size)
			rand.Read(data)
		}
		wg.Add(1)
		go func() {
			defer wg.Done()
			go func() {
				st.Write(data)
				st.Close()
			}()
			got, err := io.ReadAll(st)
			switch {
			case err != nil:
				errs[i] = fmt.Errorf("stream %d: %w", st.ID(), err)
			case !bytes.Equal(got, data):
				errs[i] = fmt.Errorf("stream %d: %d bytes back, not the %d sent", st.ID(), len(got), len(data))
			case *size == 0:
				fmt.Printf("%s\n", got)
			default:
				fmt.Printf("stream %d: %d bytes echoed\n", st.ID(), len(got))
			}
		}()
	}
	done := make(chan struct{})
	go func() { wg.Wait(); close(done) }()
	select {
	case <-done:
	case <-ctx.Done():
		return fmt.Errorf("echo: %w", ctx.Err())
	}
	return errors.Join(errs...)
}

func joinArgs(a []string) string {
	if len(a) == 0 {
		return "hello, QUIC"
	}
	var b bytes.Buffer
	for i, s := range a {
		if i > 0 {
			b.WriteByte(' ')
		}
		b.WriteString(s)
	}
	return b.String()
}
