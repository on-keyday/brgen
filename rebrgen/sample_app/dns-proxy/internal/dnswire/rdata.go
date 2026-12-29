package dnswire

import (
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"net/netip"
	"strconv"
	"strings"
)

// TypeName is the mnemonic of a record type, TYPEnnn when it has none (RFC 3597).
func TypeName(t uint16) string {
	switch t {
	case TypeA:
		return "A"
	case TypeNS:
		return "NS"
	case TypeCNAME:
		return "CNAME"
	case TypeSOA:
		return "SOA"
	case TypePTR:
		return "PTR"
	case TypeMX:
		return "MX"
	case TypeTXT:
		return "TXT"
	case TypeAAAA:
		return "AAAA"
	case TypeOPT:
		return "OPT"
	case TypeANY:
		return "ANY"
	}
	return "TYPE" + strconv.Itoa(int(t))
}

// ParseType is the record type of a mnemonic or TYPEnnn.
func ParseType(s string) (uint16, error) {
	s = strings.ToUpper(s)
	for _, t := range []uint16{TypeA, TypeNS, TypeCNAME, TypeSOA, TypePTR, TypeMX, TypeTXT, TypeAAAA, TypeOPT, TypeANY} {
		if TypeName(t) == s {
			return t, nil
		}
	}
	if v, ok := strings.CutPrefix(s, "TYPE"); ok {
		n, err := strconv.ParseUint(v, 10, 16)
		if err == nil {
			return uint16(n), nil
		}
	}
	return 0, fmt.Errorf("unknown record type %q", s)
}

func appendName(b []byte, n Name) ([]byte, error) {
	dn, err := n.Domain()
	if err != nil {
		return nil, err
	}
	return dn.Append(b)
}

// PackData is the record data of type t from its text fields as in a zone file.
// A type it does not know is written as RFC 3597 `\# <length> <hex>`.
func PackData(t uint16, fields []string) ([]byte, error) {
	need := func(n int) error {
		if len(fields) != n {
			return fmt.Errorf("%s: want %d fields, got %d", TypeName(t), n, len(fields))
		}
		return nil
	}
	if len(fields) >= 2 && fields[0] == `\#` {
		n, err := strconv.Atoi(fields[1])
		if err != nil {
			return nil, fmt.Errorf(`\# length: %w`, err)
		}
		data, err := hex.DecodeString(strings.Join(fields[2:], ""))
		if err != nil {
			return nil, fmt.Errorf(`\# data: %w`, err)
		}
		if len(data) != n {
			return nil, fmt.Errorf(`\# length %d but %d octets`, n, len(data))
		}
		return data, nil
	}
	switch t {
	case TypeA, TypeAAAA:
		if err := need(1); err != nil {
			return nil, err
		}
		a, err := netip.ParseAddr(fields[0])
		if err != nil {
			return nil, err
		}
		if t == TypeA && !a.Is4() || t == TypeAAAA && !a.Is6() {
			return nil, fmt.Errorf("%s: %s is not the right address family", TypeName(t), a)
		}
		return a.AsSlice(), nil
	case TypeNS, TypeCNAME, TypePTR:
		if err := need(1); err != nil {
			return nil, err
		}
		n, err := ParseName(fields[0])
		if err != nil {
			return nil, err
		}
		return appendName(nil, n)
	case TypeMX:
		if err := need(2); err != nil {
			return nil, err
		}
		pref, err := strconv.ParseUint(fields[0], 10, 16)
		if err != nil {
			return nil, err
		}
		n, err := ParseName(fields[1])
		if err != nil {
			return nil, err
		}
		return appendName(binary.BigEndian.AppendUint16(nil, uint16(pref)), n)
	case TypeTXT:
		var b []byte
		for _, f := range fields {
			s := strings.Trim(f, `"`)
			if len(s) > 255 {
				return nil, fmt.Errorf("TXT: string longer than 255 octets")
			}
			b = append(b, byte(len(s)))
			b = append(b, s...)
		}
		return b, nil
	case TypeSOA:
		if err := need(7); err != nil {
			return nil, err
		}
		var b []byte
		for _, f := range fields[:2] {
			n, err := ParseName(f)
			if err != nil {
				return nil, err
			}
			if b, err = appendName(b, n); err != nil {
				return nil, err
			}
		}
		for _, f := range fields[2:] {
			v, err := strconv.ParseUint(f, 10, 32)
			if err != nil {
				return nil, err
			}
			b = binary.BigEndian.AppendUint32(b, uint32(v))
		}
		return b, nil
	}
	return nil, fmt.Errorf("type %s: write the data as \\# <length> <hex>", TypeName(t))
}

// DataString is the record data as text. msg is the message the record is in and
// rr.DataOffset its place, for the names in the data that are compression pointers.
func DataString(msg []byte, rr *RR) string {
	d := rr.Data
	name := func(off int) (Name, int, error) {
		o := rr.DataOffset + off
		n, err := ReadName(msg, &o)
		return n, o - rr.DataOffset, err
	}
	unknown := func() string {
		return fmt.Sprintf(`\# %d %s`, len(d), hex.EncodeToString(d))
	}
	switch rr.Type {
	case TypeA, TypeAAAA:
		if a, ok := netip.AddrFromSlice(d); ok && (len(d) == 4) == (rr.Type == TypeA) {
			return a.String()
		}
	case TypeNS, TypeCNAME, TypePTR:
		if n, end, err := name(0); err == nil && end == len(d) {
			return n.String()
		}
	case TypeMX:
		if len(d) >= 3 {
			if n, end, err := name(2); err == nil && end == len(d) {
				return fmt.Sprintf("%d %s", binary.BigEndian.Uint16(d), n)
			}
		}
	case TypeTXT:
		var parts []string
		for i := 0; i < len(d); {
			l := int(d[i])
			if i+1+l > len(d) {
				return unknown()
			}
			parts = append(parts, strconv.Quote(string(d[i+1:i+1+l])))
			i += 1 + l
		}
		return strings.Join(parts, " ")
	case TypeSOA:
		mname, end, err := name(0)
		if err != nil {
			break
		}
		rname, end2, err := name(end)
		if err != nil || end2+20 != len(d) {
			break
		}
		v := d[end2:]
		return fmt.Sprintf("%s %s %d %d %d %d %d", mname, rname,
			binary.BigEndian.Uint32(v), binary.BigEndian.Uint32(v[4:]), binary.BigEndian.Uint32(v[8:]),
			binary.BigEndian.Uint32(v[12:]), binary.BigEndian.Uint32(v[16:]))
	}
	return unknown()
}
