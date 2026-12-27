// Driver of the cross language test for ebm2go. See ../README.md for the protocol.
package main

import (
	"bufio"
	"bytes"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"math"
	"os"
	"reflect"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"unsafe"
)

type format interface {
	Read(io.Reader) error
	Write(io.Writer) error
	DecodeSlice([]byte, *int) error
	EncodeSlice([]byte, *int) error
	Append([]byte) ([]byte, error)
	EncodedSize() (int, error)
}

var anonymous = regexp.MustCompile(`^tmp\d+$`)
var noheapUnion = regexp.MustCompile(`^Variant\d+$`)

type result struct {
	I int             `json:"i"`
	S string          `json:"s"`
	N *int            `json:"n,omitempty"`
	O *string         `json:"o,omitempty"`
	V json.RawMessage `json:"v,omitempty"`
	E string          `json:"e,omitempty"`
	C bool            `json:"c,omitempty"`
}

func dump(v reflect.Value) any {
	switch v.Kind() {
	case reflect.Bool:
		if v.Bool() {
			return 1
		}
		return 0
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		return json.RawMessage(strconv.FormatInt(v.Int(), 10))
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64:
		return json.RawMessage(strconv.FormatUint(v.Uint(), 10))
	case reflect.Float32, reflect.Float64:
		if math.IsNaN(v.Float()) {
			return "f:nan"
		}
		return fmt.Sprintf("f:%016x", math.Float64bits(v.Float()))
	case reflect.String:
		return dump(reflect.ValueOf([]byte(v.String())))
	case reflect.Slice, reflect.Array:
		out := make([]any, v.Len())
		for i := range out {
			out[i] = dump(v.Index(i))
		}
		return out
	case reflect.Pointer, reflect.Interface:
		if v.IsNil() {
			return nil
		}
		return dump(v.Elem())
	case reflect.Struct:
		out := map[string]any{}
		members(v, out)
		return out
	}
	return "unknown:" + v.Type().String()
}

// members puts the fields of v into out. A key that starts with "?" comes from a getter:
// a getter exists for a packed bit field, which has no field of its own, but also for a
// member of a union, where it gives a zero value when the member is absent.
func members(v reflect.Value, out map[string]any) {
	if !v.CanAddr() {
		c := reflect.New(v.Type()).Elem()
		c.Set(v)
		v = c
	}
	t := v.Type()
	for i := 0; i < t.NumField(); i++ {
		name := t.Field(i).Name
		f := reflect.NewAt(t.Field(i).Type, unsafe.Pointer(v.Field(i).UnsafeAddr())).Elem()
		inner := f
		for inner.Kind() == reflect.Interface || inner.Kind() == reflect.Pointer {
			if inner.IsNil() {
				break
			}
			inner = inner.Elem()
		}
		if anonymous.MatchString(name) {
			switch inner.Kind() {
			case reflect.Struct:
				if f.Kind() == reflect.Struct && noheapUnion.MatchString(f.Type().Name()) {
					// it holds every variant; the getters give the members of the active one
					if needsState(reflect.PointerTo(t)) {
						out["#unread"] = 1
					}
					continue
				}
				members(inner, out)
				continue
			case reflect.Slice, reflect.Array:
			default:
				continue // packed bit fields, or an empty union
			}
		}
		if d := dump(f); d != nil {
			out[name] = d
		}
	}
	p := v.Addr()
	for i := 0; i < p.NumMethod(); i++ {
		m := p.Type().Method(i)
		if m.Type.NumIn() != 1 || m.Type.NumOut() != 1 || m.Name == "String" || strings.HasPrefix(m.Name, "Must") {
			continue
		}
		if d := dump(p.Method(i).Call(nil)[0]); d != nil {
			out["?"+m.Name] = d
		}
	}
}

// needsState reports whether t has a getter that cannot be called here, because it takes a state.
func needsState(t reflect.Type) bool {
	for i := 0; i < t.NumMethod(); i++ {
		m := t.Method(i)
		if m.Type.NumIn() > 1 && m.Type.NumOut() == 1 && m.Type.Out(0).Kind() == reflect.Pointer && !strings.HasSuffix(m.Name, "_impl") {
			return true
		}
	}
	return false
}

func guard(res *result, phase string, f func() error) (ok bool) {
	defer func() {
		if r := recover(); r != nil {
			res.S, res.E, res.C, ok = phase, fmt.Sprintf("panic: %v", r), true, false
		}
	}()
	if err := f(); err != nil {
		res.S, res.E = phase, err.Error()
		return false
	}
	return true
}

// --reuse: one object for all inputs of a format
var reused = map[string]format{}

func targetOf(name string) format {
	if _, reuse := os.LookupEnv("EBM_CROSS_REUSE"); !reuse {
		return newFormat(name)
	}
	if _, ok := reused[name]; !ok {
		reused[name] = newFormat(name)
	}
	return reused[name]
}

func run(mode string, name string, data []byte) (res result) {
	target := targetOf(name)
	consumed := 0
	if !guard(&res, "decode", func() error {
		if mode == "slice" {
			return target.DecodeSlice(data, &consumed)
		}
		r := bytes.NewReader(data)
		err := target.Read(r)
		consumed = len(data) - r.Len()
		return err
	}) {
		return
	}
	res.N = &consumed
	if !guard(&res, "dump", func() (err error) {
		res.V, err = json.Marshal(dump(reflect.ValueOf(target)))
		return
	}) {
		return
	}
	var out []byte
	if !guard(&res, "encode", func() (err error) {
		if mode == "slice" {
			size, err := target.EncodedSize()
			if err != nil {
				return err
			}
			buf := make([]byte, size)
			off := 0
			if err := target.EncodeSlice(buf, &off); err != nil {
				return err
			}
			if out = buf[:off]; off != size {
				return fmt.Errorf("EncodedSize gives %d but EncodeSlice wrote %d", size, off)
			}
			appended, err := target.Append(nil)
			if err != nil {
				return err
			}
			if !bytes.Equal(appended, out) {
				return fmt.Errorf("Append gives %x but EncodeSlice gives %x", appended, out)
			}
			return nil
		}
		var w bytes.Buffer
		err = target.Write(&w)
		out = w.Bytes()
		return
	}) {
		return
	}
	hexa := hex.EncodeToString(out)
	res.S, res.O = "ok", &hexa
	return
}

func main() {
	mode, cases := os.Args[1], os.Args[2]
	start, _ := strconv.Atoi(os.Args[3])
	f, err := os.Open(cases)
	if err != nil {
		panic(err)
	}
	sc := bufio.NewScanner(f)
	sc.Buffer(nil, 1<<26)
	for i := 0; sc.Scan(); i++ {
		if i < start {
			continue
		}
		name, hexa, _ := strings.Cut(sc.Text(), "\t")
		data, err := hex.DecodeString(hexa)
		if err != nil {
			panic(err)
		}
		res := run(mode, name, data)
		res.I = i
		line, err := json.Marshal(res)
		if err != nil {
			panic(err)
		}
		os.Stdout.Write(append(line, '\n'))
		if i%64 == 0 {
			runtime.GC()
		}
	}
}
