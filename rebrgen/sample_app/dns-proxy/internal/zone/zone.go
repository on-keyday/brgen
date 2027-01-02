// Package zone holds the records the proxy answers itself, read from a small zone file.
//
// The file has one record a line: `<name> <ttl> [IN] <type> <data...>`. A name with no
// dot at the end is under $ORIGIN, `@` is $ORIGIN itself. `;` starts a comment. Types
// it does not know are written as `TYPEnnn \# <length> <hex>` (RFC 3597). The SOA
// records say which zones the proxy is the authority of.
package zone

import (
	"bufio"
	"fmt"
	"io"
	"os"
	"strconv"
	"strings"

	"brgen.sample/dnsproxy/internal/dnswire"
)

type Zone struct {
	records map[string][]dnswire.RR // name key -> its records
	apexes  []dnswire.Name          // owners of the SOA records
}

func LoadFile(path string) (*Zone, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return Load(f, path)
}

func Load(r io.Reader, file string) (*Zone, error) {
	z := &Zone{records: map[string][]dnswire.RR{}}
	var origin dnswire.Name
	sc := bufio.NewScanner(r)
	line := 0
	for sc.Scan() {
		line++
		text := sc.Text()
		if i := strings.IndexByte(text, ';'); i >= 0 && !strings.Contains(text[:i], `"`) {
			text = text[:i]
		}
		fields := splitFields(text)
		if len(fields) == 0 {
			continue
		}
		errf := func(format string, a ...any) error {
			return fmt.Errorf("%s:%d: %s", file, line, fmt.Sprintf(format, a...))
		}
		if strings.EqualFold(fields[0], "$ORIGIN") {
			if len(fields) != 2 {
				return nil, errf("$ORIGIN <name>")
			}
			n, err := dnswire.ParseName(fields[1])
			if err != nil {
				return nil, errf("%v", err)
			}
			origin = n
			continue
		}
		if len(fields) < 4 {
			return nil, errf("want <name> <ttl> [IN] <type> <data...>")
		}
		name, err := absName(fields[0], origin)
		if err != nil {
			return nil, errf("%v", err)
		}
		ttl, err := strconv.ParseUint(fields[1], 10, 32)
		if err != nil {
			return nil, errf("ttl: %v", err)
		}
		rest := fields[2:]
		if strings.EqualFold(rest[0], "IN") {
			rest = rest[1:]
		}
		if len(rest) < 1 {
			return nil, errf("no type")
		}
		typ, err := dnswire.ParseType(rest[0])
		if err != nil {
			return nil, errf("%v", err)
		}
		args := rest[1:]
		// names in the data are under $ORIGIN too
		switch typ {
		case dnswire.TypeNS, dnswire.TypeCNAME, dnswire.TypePTR:
			if len(args) == 1 {
				args = []string{absText(args[0], origin)}
			}
		case dnswire.TypeMX:
			if len(args) == 2 {
				args = []string{args[0], absText(args[1], origin)}
			}
		case dnswire.TypeSOA:
			if len(args) == 7 {
				args = append([]string{absText(args[0], origin), absText(args[1], origin)}, args[2:]...)
			}
		}
		data, err := dnswire.PackData(typ, args)
		if err != nil {
			return nil, errf("%v", err)
		}
		key := name.Key()
		z.records[key] = append(z.records[key], dnswire.RR{Name: name, Type: typ, Class: dnswire.ClassIN, TTL: uint32(ttl), Data: data})
		if typ == dnswire.TypeSOA {
			z.apexes = append(z.apexes, name)
		}
	}
	if err := sc.Err(); err != nil {
		return nil, err
	}
	return z, nil
}

// splitFields splits on spaces but keeps a "quoted string" as one field.
func splitFields(s string) []string {
	var out []string
	for i := 0; i < len(s); {
		switch {
		case s[i] == ' ' || s[i] == '\t':
			i++
		case s[i] == '"':
			j := strings.IndexByte(s[i+1:], '"')
			if j < 0 {
				out = append(out, s[i:])
				return out
			}
			out = append(out, s[i:i+j+2])
			i += j + 2
		default:
			j := strings.IndexAny(s[i:], " \t")
			if j < 0 {
				out = append(out, s[i:])
				return out
			}
			out = append(out, s[i:i+j])
			i += j
		}
	}
	return out
}

func absText(s string, origin dnswire.Name) string {
	if s == "@" {
		return origin.String()
	}
	if strings.HasSuffix(s, ".") {
		return s
	}
	return s + "." + origin.String()
}

func absName(s string, origin dnswire.Name) (dnswire.Name, error) {
	return dnswire.ParseName(absText(s, origin))
}

// Result is what the zone says about a question.
type Result struct {
	Authoritative bool // the name is in a zone of the file
	NXDomain      bool
	Answers       []dnswire.RR
	Authorities   []dnswire.RR
}

func (z *Zone) apexOf(n dnswire.Name) dnswire.Name {
	var best dnswire.Name
	found := false
	for _, a := range z.apexes {
		if n.IsSubdomainOf(a) && (!found || len(a) > len(best)) {
			best, found = a, true
		}
	}
	if !found {
		return nil
	}
	return best
}

// Lookup answers q from the zone. A result that is not Authoritative means the zone
// knows nothing of the name and the question goes upstream.
func (z *Zone) Lookup(q dnswire.Question) Result {
	var res Result
	name := q.Name
	apex := z.apexOf(name)
	// a name with records but no SOA above it is answered too
	if apex == nil && z.records[name.Key()] == nil {
		return res
	}
	res.Authoritative = true
	for hops := 0; hops < 8; hops++ {
		rrs := z.records[name.Key()]
		var cname *dnswire.RR
		matched := false
		for i := range rrs {
			rr := rrs[i]
			// the owner as the question wrote it
			rr.Name = name
			if rr.Type == q.Type || q.Type == dnswire.TypeANY {
				res.Answers = append(res.Answers, rr)
				matched = true
			} else if rr.Type == dnswire.TypeCNAME {
				cname = &rr
			}
		}
		if matched || cname == nil {
			if !matched && len(res.Answers) == 0 && rrs == nil {
				res.NXDomain = true
			}
			break
		}
		res.Answers = append(res.Answers, *cname)
		// follow the CNAME while it stays in the zone
		off := 0
		target, err := dnswire.ReadName(cname.Data, &off)
		if err != nil || z.apexOf(target) == nil && z.records[target.Key()] == nil {
			break
		}
		name = target
	}
	if len(res.Answers) == 0 && apex != nil {
		for _, rr := range z.records[apex.Key()] {
			if rr.Type == dnswire.TypeSOA {
				res.Authorities = append(res.Authorities, rr)
			}
		}
	}
	return res
}
