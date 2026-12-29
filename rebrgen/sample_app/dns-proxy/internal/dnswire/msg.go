package dnswire

import (
	"errors"
	"fmt"

	"brgen.sample/dnsproxy/internal/dnsmsg"
)

// Record types and classes the proxy looks at.
const (
	TypeA     = 1
	TypeNS    = 2
	TypeCNAME = 5
	TypeSOA   = 6
	TypePTR   = 12
	TypeMX    = 15
	TypeTXT   = 16
	TypeAAAA  = 28
	TypeOPT   = 41
	TypeANY   = 255

	ClassIN = 1
)

// HeaderLen is the size of the DNS header.
const HeaderLen = 12

type Question struct {
	Name  Name
	Type  uint16
	Class uint16
}

// RR is a resource record. Data is the record data as it is in the message (a part
// of it after Parse); names in it may be compression pointers into that message.
type RR struct {
	Name  Name
	Type  uint16
	Class uint16
	TTL   uint32
	Data  []byte
	// Offset is where the record starts in the message it was parsed from,
	// DataOffset where its data starts.
	Offset, DataOffset int
}

// Msg is a whole message with the names expanded.
type Msg struct {
	Header      dnsmsg.DNSHeader
	Questions   []Question
	Answers     []RR
	Authorities []RR
	Additionals []RR
	// Raw is the message Parse read; the Data of the records points into it.
	Raw []byte
}

// Parse decodes msg part by part with the generated decoders (DecodeSlice moves an
// offset), so that the offset of each part is known: names point to offsets.
// The parts point into msg (no copy).
func Parse(msg []byte) (*Msg, error) {
	m := &Msg{Raw: msg}
	off := 0
	if err := m.Header.DecodeSlice(msg, &off); err != nil {
		return nil, fmt.Errorf("header: %w", err)
	}
	for i := 0; i < int(m.Header.QueryCount); i++ {
		var q dnsmsg.DNSQuestion
		if err := q.DecodeSlice(msg, &off); err != nil {
			return nil, fmt.Errorf("question %d: %w", i, err)
		}
		name, err := Expand(msg, &q.Name)
		if err != nil {
			return nil, fmt.Errorf("question %d: %w", i, err)
		}
		m.Questions = append(m.Questions, Question{Name: name, Type: q.Type, Class: q.Class})
	}
	sections := []struct {
		count uint16
		dst   *[]RR
		name  string
	}{
		{m.Header.AnswerCount, &m.Answers, "answer"},
		{m.Header.AuthorityCount, &m.Authorities, "authority"},
		{m.Header.AdditionalCount, &m.Additionals, "additional"},
	}
	for _, s := range sections {
		for i := 0; i < int(s.count); i++ {
			start := off
			var rr dnsmsg.DNSResourceRecord
			if err := rr.DecodeSlice(msg, &off); err != nil {
				return nil, fmt.Errorf("%s %d: %w", s.name, i, err)
			}
			name, err := Expand(msg, &rr.Name)
			if err != nil {
				return nil, fmt.Errorf("%s %d: %w", s.name, i, err)
			}
			*s.dst = append(*s.dst, RR{
				Name: name, Type: rr.Type, Class: rr.Class, TTL: rr.Ttl, Data: rr.Data,
				Offset: start, DataOffset: off - len(rr.Data),
			})
		}
	}
	return m, nil
}

// OPT is the EDNS record of the message, or nil.
func (m *Msg) OPT() *RR {
	for i := range m.Additionals {
		if m.Additionals[i].Type == TypeOPT {
			return &m.Additionals[i]
		}
	}
	return nil
}

// UDPSize is the largest UDP response the sender of m takes: 512 without EDNS.
func (m *Msg) UDPSize() int {
	if opt := m.OPT(); opt != nil && opt.Class > 512 {
		return int(opt.Class)
	}
	return 512
}

// Pack encodes m with the generated encoders. Owner and question names are compressed;
// record data is written as it is, so it must not hold pointers into another message.
// The counts of the header are set from the sections.
func Pack(m *Msg) ([]byte, error) {
	h := m.Header
	if len(m.Questions) > 0xffff || len(m.Answers) > 0xffff || len(m.Authorities) > 0xffff || len(m.Additionals) > 0xffff {
		return nil, errors.New("pack: too many records")
	}
	h.QueryCount = uint16(len(m.Questions))
	h.AnswerCount = uint16(len(m.Answers))
	h.AuthorityCount = uint16(len(m.Authorities))
	h.AdditionalCount = uint16(len(m.Additionals))
	buf, err := h.Append(make([]byte, 0, 512))
	if err != nil {
		return nil, fmt.Errorf("pack header: %w", err)
	}
	var comp Compressor
	for i, q := range m.Questions {
		dn, err := comp.Domain(q.Name, len(buf))
		if err != nil {
			return nil, err
		}
		wq := dnsmsg.DNSQuestion{Name: dn, Type: q.Type, Class: q.Class}
		if buf, err = wq.Append(buf); err != nil {
			return nil, fmt.Errorf("pack question %d: %w", i, err)
		}
	}
	for _, sec := range [][]RR{m.Answers, m.Authorities, m.Additionals} {
		for i := range sec {
			rr := &sec[i]
			dn, err := comp.Domain(rr.Name, len(buf))
			if err != nil {
				return nil, err
			}
			w := dnsmsg.DNSResourceRecord{Name: dn, Type: rr.Type, Class: rr.Class, Ttl: rr.TTL}
			if !w.SetData(rr.Data) {
				return nil, fmt.Errorf("pack %s: record data of %d octets", rr.Name, len(rr.Data))
			}
			if buf, err = w.Append(buf); err != nil {
				return nil, fmt.Errorf("pack %s: %w", rr.Name, err)
			}
		}
	}
	return buf, nil
}

// SetID writes id into the header of msg in place.
func SetID(msg []byte, id uint16) error {
	var h dnsmsg.DNSHeader
	off := 0
	if err := h.DecodeSlice(msg, &off); err != nil {
		return err
	}
	h.Id = id
	off = 0
	return h.EncodeSlice(msg, &off)
}

// RewriteTTLs changes the TTL of every record of msg but OPT in place, with the
// generated decoder and encoder of a record at its offset: the record is written back
// as it was read (its name keeps its pointers), so nothing else of msg moves.
func RewriteTTLs(msg []byte, f func(ttl uint32) uint32) error {
	m, err := Parse(msg)
	if err != nil {
		return err
	}
	for _, sec := range [][]RR{m.Answers, m.Authorities, m.Additionals} {
		for _, rr := range sec {
			if rr.Type == TypeOPT {
				continue
			}
			off := rr.Offset
			var w dnsmsg.DNSResourceRecord
			if err := w.DecodeSlice(msg, &off); err != nil {
				return err
			}
			w.Ttl = f(w.Ttl)
			off = rr.Offset
			if err := w.EncodeSlice(msg, &off); err != nil {
				return err
			}
		}
	}
	return nil
}

// MinTTL is the smallest TTL of the records of m but OPT, and false if it has none.
func (m *Msg) MinTTL() (uint32, bool) {
	found := false
	var min uint32
	for _, sec := range [][]RR{m.Answers, m.Authorities, m.Additionals} {
		for _, rr := range sec {
			if rr.Type == TypeOPT {
				continue
			}
			if !found || rr.TTL < min {
				min = rr.TTL
				found = true
			}
		}
	}
	return min, found
}
