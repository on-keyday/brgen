// Package dnswire is the hand-written layer over the generated dnsmsg package:
// names with compression pointers, whole messages with the offsets of their parts,
// and the record data the proxy needs to read or write.
package dnswire

import (
	"bytes"
	"errors"
	"fmt"
	"strconv"
	"strings"

	"brgen.sample/dnsproxy/internal/dnsmsg"
)

// Name is a domain name as its labels, without the empty root label.
// The case of the labels is kept as it was received.
type Name [][]byte

// maxPointers is how many compression pointers a name may follow; more is a loop.
const maxPointers = 64

var (
	ErrPointerLoop   = errors.New("dns name: too many compression pointers (loop)")
	ErrPointerTarget = errors.New("dns name: compression pointer out of the message")
	ErrNameTooLong   = errors.New("dns name: longer than 255 octets")
)

// ReadName decodes the name at *off in msg and moves *off past it (past the first
// pointer, not past what it points to), then follows the compression pointers.
func ReadName(msg []byte, off *int) (Name, error) {
	var dn dnsmsg.DomainName
	if err := dn.DecodeSlice(msg, off); err != nil {
		return nil, err
	}
	return Expand(msg, &dn)
}

// Expand gives the full name of dn, a name decoded from msg, following its pointers.
// The generated DomainName stops at a pointer: the name it points to is in msg.
func Expand(msg []byte, dn *dnsmsg.DomainName) (Name, error) {
	var name Name
	total := 1 // the root label
	cur := dn
	for hops := 0; ; {
		next := -1
		for i := range cur.Labels {
			l := &cur.Labels[i]
			if p := l.Pointer(); p != nil {
				next = int(*p)
				break
			}
			lab := l.Label()
			if lab == nil {
				return nil, fmt.Errorf("dns name: label with prefix %d", l.Prefix)
			}
			if len(*lab) == 0 {
				return name, nil
			}
			total += 1 + len(*lab)
			if total > 255 {
				return nil, ErrNameTooLong
			}
			name = append(name, *lab)
		}
		if next < 0 {
			// DomainName.decode stops only at a pointer or the root label
			return nil, errors.New("dns name: no end")
		}
		hops++
		if hops > maxPointers {
			return nil, ErrPointerLoop
		}
		if next >= len(msg) {
			return nil, ErrPointerTarget
		}
		var target dnsmsg.DomainName
		off := next
		if err := target.DecodeSlice(msg, &off); err != nil {
			return nil, fmt.Errorf("dns name at offset %d: %w", next, err)
		}
		cur = &target
	}
}

// ParseName makes a name of the text "www.example.com." (the last dot may be left out).
// A backslash escapes the next character (\. is a dot in a label) or is \DDD.
func ParseName(s string) (Name, error) {
	if s == "." || s == "" {
		return Name{}, nil
	}
	var name Name
	var cur []byte
	for i := 0; i < len(s); i++ {
		c := s[i]
		switch {
		case c == '\\' && i+3 < len(s) && isDigit(s[i+1]) && isDigit(s[i+2]) && isDigit(s[i+3]):
			v, _ := strconv.Atoi(s[i+1 : i+4])
			if v > 255 {
				return nil, fmt.Errorf("dns name %q: \\%03d is not a byte", s, v)
			}
			cur = append(cur, byte(v))
			i += 3
		case c == '\\' && i+1 < len(s):
			cur = append(cur, s[i+1])
			i++
		case c == '.':
			if len(cur) == 0 {
				return nil, fmt.Errorf("dns name %q: empty label", s)
			}
			name = append(name, cur)
			cur = nil
		default:
			cur = append(cur, c)
		}
	}
	if len(cur) > 0 {
		name = append(name, cur)
	}
	total := 1
	for _, l := range name {
		if len(l) > 63 {
			return nil, fmt.Errorf("dns name %q: label longer than 63 octets", s)
		}
		total += 1 + len(l)
	}
	if total > 255 {
		return nil, ErrNameTooLong
	}
	return name, nil
}

func isDigit(c byte) bool { return '0' <= c && c <= '9' }

// String is the name as text with a dot at the end, escaping dots and bytes that are not printable.
func (n Name) String() string {
	if len(n) == 0 {
		return "."
	}
	var b strings.Builder
	for _, l := range n {
		for _, c := range l {
			switch {
			case c == '.' || c == '\\':
				b.WriteByte('\\')
				b.WriteByte(c)
			case c < 0x21 || c > 0x7e:
				fmt.Fprintf(&b, "\\%03d", c)
			default:
				b.WriteByte(c)
			}
		}
		b.WriteByte('.')
	}
	return b.String()
}

// Key is the name in lower case, for comparing names (DNS names do not care about ASCII case).
func (n Name) Key() string {
	return strings.ToLower(n.String())
}

// Equal compares two names without the ASCII case.
func (n Name) Equal(o Name) bool {
	if len(n) != len(o) {
		return false
	}
	for i := range n {
		if !bytes.EqualFold(n[i], o[i]) {
			return false
		}
	}
	return true
}

// IsSubdomainOf says whether n is zone or below it.
func (n Name) IsSubdomainOf(zone Name) bool {
	if len(n) < len(zone) {
		return false
	}
	return n[len(n)-len(zone):].Equal(zone)
}

func dataLabel(b []byte) (dnsmsg.DNSLabel, error) {
	var l dnsmsg.DNSLabel
	// the setter picks the case of the union from Prefix: it must be set first
	l.Prefix = 0
	if !l.SetLabel(b) {
		return l, fmt.Errorf("dns name: label of %d octets", len(b))
	}
	return l, nil
}

func pointerLabel(off int) dnsmsg.DNSLabel {
	var l dnsmsg.DNSLabel
	l.Prefix = 3
	l.SetPointer(uint16(off))
	return l
}

// Domain is the name without compression, as the generated type.
func (n Name) Domain() (dnsmsg.DomainName, error) {
	var dn dnsmsg.DomainName
	for _, lab := range n {
		l, err := dataLabel(lab)
		if err != nil {
			return dn, err
		}
		dn.Labels = append(dn.Labels, l)
	}
	root, _ := dataLabel(nil)
	dn.Labels = append(dn.Labels, root)
	return dn, nil
}

// Compressor writes names with pointers to the names already written in the message.
type Compressor struct {
	offsets map[string]int // suffix (Key) -> its offset in the message
}

// Domain is the name n written at offset at of the message: its labels until a suffix
// already written, and a pointer to it.
func (c *Compressor) Domain(n Name, at int) (dnsmsg.DomainName, error) {
	if c.offsets == nil {
		c.offsets = map[string]int{}
	}
	var dn dnsmsg.DomainName
	pos := at
	for i := range n {
		key := n[i:].Key()
		if off, ok := c.offsets[key]; ok {
			dn.Labels = append(dn.Labels, pointerLabel(off))
			return dn, nil
		}
		if pos < 0x4000 {
			c.offsets[key] = pos
		}
		l, err := dataLabel(n[i])
		if err != nil {
			return dn, err
		}
		dn.Labels = append(dn.Labels, l)
		pos += 1 + len(n[i])
	}
	root, _ := dataLabel(nil)
	dn.Labels = append(dn.Labels, root)
	return dn, nil
}
