package quic

import (
	"bytes"
	"context"
	"crypto/tls"
	"fmt"
	"io"
	"math/rand"
	"net"
	"sync"
	"testing"
	"time"

	"brgen.sample/quicecho/internal/certs"
	"brgen.sample/quicecho/internal/lossy"
)

type setup struct {
	rates lossy.Rates
	seed  int64
}

func listenUDP(t *testing.T) net.PacketConn {
	pc, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	return pc
}

// echo runs a server that echoes each stream, and a client that sends size bytes on each of
// streams streams and checks what comes back.
func echo(t *testing.T, s setup, streams, size int) {
	t.Helper()
	cert, pemData, err := certs.New()
	if err != nil {
		t.Fatal(err)
	}
	var logs bytes.Buffer
	var logMu sync.Mutex
	logf := func(format string, a ...any) {
		logMu.Lock()
		defer logMu.Unlock()
		if logs.Len() < 1<<20 {
			logs.WriteString(time.Now().Format("15:04:05.000 "))
			logs.WriteString(fmt.Sprintf(format, a...))
			logs.WriteByte('\n')
		}
	}
	defer func() {
		if t.Failed() {
			t.Logf("log:\n%s", logs.String())
		}
	}()
	rng := rand.New(rand.NewSource(s.seed))
	serverPC := lossy.New(listenUDP(t), s.rates, rng.Int63())
	clientPC := lossy.New(listenUDP(t), s.rates, rng.Int63())
	defer clientPC.Close()

	l := Listen(serverPC, &Config{TLS: &tls.Config{Certificates: []tls.Certificate{cert}, NextProtos: []string{"echo"}}, Logf: logf})
	defer l.Close()
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	go func() {
		for {
			c, err := l.Accept(ctx)
			if err != nil {
				return
			}
			go func() {
				for {
					st, err := c.AcceptStream(ctx)
					if err != nil {
						return
					}
					go func() {
						io.Copy(st, st)
						st.Close()
					}()
				}
			}()
		}
	}()

	conf := &Config{TLS: &tls.Config{RootCAs: certs.Pool(pemData), ServerName: certs.ServerName, NextProtos: []string{"echo"}}, Logf: logf}
	c, err := Dial(ctx, clientPC, serverPC.LocalAddr(), conf)
	if err != nil {
		t.Fatalf("dial: %v", err)
	}
	var wg sync.WaitGroup
	errs := make(chan error, streams)
	for i := 0; i < streams; i++ {
		st, err := c.OpenStream()
		if err != nil {
			t.Fatal(err)
		}
		data := make([]byte, size)
		rng.Read(data)
		wg.Add(1)
		go func() {
			defer wg.Done()
			go func() {
				st.Write(data)
				st.Close()
			}()
			got, err := io.ReadAll(st)
			if err != nil {
				errs <- err
				return
			}
			if !bytes.Equal(got, data) {
				errs <- fmt.Errorf("stream %d: %d bytes back, %d sent, equal prefix %v", st.ID(), len(got), len(data), bytes.HasPrefix(data, got))
			}
		}()
	}
	wg.Wait()
	close(errs)
	for err := range errs {
		t.Error(err)
	}
	c.Close()
	if err := c.Err(); err != nil {
		if pe, ok := err.(*appError); !ok || pe.code != 0 {
			t.Errorf("close: %v", err)
		}
	}
	t.Logf("client %s; server %s", clientPC.Stats(), serverPC.Stats())
}

func TestEcho(t *testing.T) {
	echo(t, setup{seed: 1}, 3, 100000)
}

// a bad path both ways: 10% of the datagrams dropped, 10% held back after the next one, 5%
// with a bit flipped
func TestEchoLossy(t *testing.T) {
	for seed := int64(1); seed <= 5; seed++ {
		echo(t, setup{lossy.Rates{Drop: 0.1, Reorder: 0.1, Corrupt: 0.05}, seed}, 2, 50000)
	}
}
