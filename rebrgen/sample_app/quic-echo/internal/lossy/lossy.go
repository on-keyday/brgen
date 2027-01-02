// Package lossy is a net.PacketConn that drops, reorders (holds back) and breaks (flips a bit
// of) the datagrams it sends, at random by a seed: the bad path of the tests.
package lossy

import (
	"fmt"
	"math/rand"
	"net"
	"sync"
)

// Rates are the chances of a datagram to be dropped, held back, or broken.
type Rates struct {
	Drop, Reorder, Corrupt float64
}

// Conn is a PacketConn with a bad path out.
type Conn struct {
	net.PacketConn
	rates                            Rates
	mu                               sync.Mutex
	rng                              *rand.Rand
	held                             []held
	sent, dropped, reordered, broken int
}

type held struct {
	d    []byte
	addr net.Addr
}

// New wraps pc.
func New(pc net.PacketConn, r Rates, seed int64) *Conn {
	return &Conn{PacketConn: pc, rates: r, rng: rand.New(rand.NewSource(seed))}
}

func (c *Conn) WriteTo(p []byte, addr net.Addr) (int, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.sent++
	x := c.rng.Float64()
	switch {
	case x < c.rates.Drop:
		c.dropped++
		return len(p), nil
	case x < c.rates.Drop+c.rates.Corrupt:
		c.broken++
		d := append([]byte(nil), p...)
		d[c.rng.Intn(len(d))] ^= byte(1 << c.rng.Intn(8))
		_, err := c.PacketConn.WriteTo(d, addr)
		return len(p), err
	case x < c.rates.Drop+c.rates.Corrupt+c.rates.Reorder:
		c.reordered++
		c.held = append(c.held, held{append([]byte(nil), p...), addr})
		return len(p), nil
	}
	if _, err := c.PacketConn.WriteTo(p, addr); err != nil {
		return 0, err
	}
	for _, h := range c.held { // what was held back goes after this one
		c.PacketConn.WriteTo(h.d, h.addr)
	}
	c.held = nil
	return len(p), nil
}

// Stats tells what happened to the datagrams.
func (c *Conn) Stats() string {
	c.mu.Lock()
	defer c.mu.Unlock()
	return fmt.Sprintf("%d datagrams (dropped %d, reordered %d, broken %d)", c.sent, c.dropped, c.reordered, c.broken)
}
