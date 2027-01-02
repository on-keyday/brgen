// Package cache keeps upstream responses until their smallest TTL runs out, and gives
// them back with the TTLs lowered by the time they spent in the cache.
package cache

import (
	"strconv"
	"sync"
	"time"

	"brgen.sample/dnsproxy/internal/dnswire"
)

type entry struct {
	msg     []byte // the response as the upstream sent it (its own copy)
	stored  time.Time
	expires time.Time
}

type Cache struct {
	mu      sync.Mutex
	entries map[string]entry
	max     int
	now     func() time.Time
}

// New makes a cache of at most max responses.
func New(max int) *Cache {
	return &Cache{entries: map[string]entry{}, max: max, now: time.Now}
}

// SetClock replaces the clock (for tests).
func (c *Cache) SetClock(now func() time.Time) { c.now = now }

func Key(q dnswire.Question) string {
	return q.Name.Key() + "/" + strconv.Itoa(int(q.Type)) + "/" + strconv.Itoa(int(q.Class))
}

// Put keeps resp for q when it can be kept: a whole answer (not truncated) with a
// NOERROR or NXDOMAIN code and records with a TTL above 0.
func (c *Cache) Put(q dnswire.Question, resp []byte, m *dnswire.Msg) {
	if m.Header.Truncated() {
		return
	}
	switch m.Header.ReturnCode() {
	case 0, 3: // NOERROR, NXDOMAIN
	default:
		return
	}
	ttl, ok := m.MinTTL()
	if !ok || ttl == 0 {
		return
	}
	now := c.now()
	c.mu.Lock()
	defer c.mu.Unlock()
	if len(c.entries) >= c.max {
		// drop what has run out; if still full, drop any one
		for k, e := range c.entries {
			if !now.Before(e.expires) {
				delete(c.entries, k)
			}
		}
		for k := range c.entries {
			if len(c.entries) < c.max {
				break
			}
			delete(c.entries, k)
		}
	}
	c.entries[Key(q)] = entry{msg: append([]byte(nil), resp...), stored: now, expires: now.Add(time.Duration(ttl) * time.Second)}
}

// Get is a copy of the response kept for q with the TTLs lowered by its age, with id
// as the message ID, or nil.
func (c *Cache) Get(q dnswire.Question, id uint16) []byte {
	now := c.now()
	c.mu.Lock()
	e, ok := c.entries[Key(q)]
	if ok && !now.Before(e.expires) {
		delete(c.entries, Key(q))
		ok = false
	}
	c.mu.Unlock()
	if !ok {
		return nil
	}
	age := uint32(now.Sub(e.stored) / time.Second)
	msg := append([]byte(nil), e.msg...)
	if err := dnswire.RewriteTTLs(msg, func(ttl uint32) uint32 {
		if ttl <= age {
			return 0
		}
		return ttl - age
	}); err != nil {
		return nil
	}
	if err := dnswire.SetID(msg, id); err != nil {
		return nil
	}
	return msg
}

func (c *Cache) Len() int {
	c.mu.Lock()
	defer c.mu.Unlock()
	return len(c.entries)
}
