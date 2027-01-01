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

// A field that the .bgn does not name (the holder of a union, the storage of a group of bit fields,
// a field without a name) is not exported: ebm2go exports every name of the .bgn and none of its own
// (ADR 0044). unnamedFields (formats.go, from the test_info.json of ebm2go) has the names of the place
// of them too. A union of the noheap mode is a struct that holds every variant: its type is in
// unionTypes (the union_types of the test_info.json).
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
		defer func(s map[reflect.Type]reflect.Value) { states = s }(states)
		states = nil // an element was decoded with the state of its time, not with the last one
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

// plain is a name without case and _, as run.py compares it. A name with ? in front keeps it.
func plain(name string) string {
	return strings.ToLower(strings.ReplaceAll(name, "_", ""))
}

// members puts the fields of v into out. A key that starts with "?" comes from a getter:
// a getter exists for a packed bit field, which has no field of its own, but also for a
// member of a union, where it gives nil when the member is absent.
func members(v reflect.Value, out map[string]any) {
	if !v.CanAddr() {
		c := reflect.New(v.Type()).Elem()
		c.Set(v)
		v = c
	}
	t := v.Type()
	noheap := false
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
		if unnamedFields[name] || !t.Field(i).IsExported() {
			switch inner.Kind() {
			case reflect.Struct:
				if f.Kind() == reflect.Struct && (unionTypes[f.Type().Name()] || noheapUnion.MatchString(f.Type().Name())) {
					// it holds every variant; the getters give the members of the active one
					noheap = true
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
	stored := map[string]bool{}
	for name := range out {
		stored[plain(name)] = true
	}
	p := v.Addr()
	for i := 0; i < p.NumMethod(); i++ {
		m := p.Type().Method(i)
		// The storage gave it already, and run.py takes that one. To write both would double the
		// output for each level of a format that holds itself.
		if stored[plain(m.Name)] {
			continue
		}
		if noheap && isStateGetter(m) {
			if args, ok := stateArgs(m.Type, 1); !ok {
				out["#unread"] = 1
			} else if d := dump(p.Method(i).Call(args)[0]); d != nil {
				out["?"+m.Name] = d
			}
			continue
		}
		if m.Type.NumIn() != 1 || m.Type.NumOut() != 1 || m.Name == "String" || strings.HasPrefix(m.Name, "Must") {
			continue
		}
		if d := dump(p.Method(i).Call(nil)[0]); d != nil {
			out["?"+m.Name] = d
		}
	}
}

// states has the states that the current object was decoded with, by the type of the argument.
var states map[reflect.Type]reflect.Value

func isStateGetter(m reflect.Method) bool {
	return m.Type.NumIn() > 1 && m.Type.NumOut() == 1 && m.Type.Out(0).Kind() == reflect.Pointer && !strings.HasSuffix(m.Name, "_impl")
}

// stateArgs gives the states for the arguments of a method from the one at index `from`.
func stateArgs(t reflect.Type, from int) (args []reflect.Value, ok bool) {
	for i := from; i < t.NumIn(); i++ {
		s, ok := states[t.In(i)]
		if !ok {
			return nil, false
		}
		args = append(args, s)
	}
	return args, true
}

// wholeBytes is brgenWholeBytes of the generated code, which is there only for a format that
// reads data at an offset: the public Read and DecodeSlice give it to the state as WholeInput.
func wholeBytes(data []byte) func(offset uint64, length int64) ([]byte, error) {
	return func(offset uint64, length int64) ([]byte, error) {
		size := uint64(len(data))
		if offset > size || length > 0 && uint64(length) > size-offset {
			return nil, fmt.Errorf("subrange out of the input: %d bytes at offset %d, but the input has %d", length, offset, size)
		}
		if length < 0 {
			return data[offset:], nil
		}
		return data[offset : offset+uint64(length)], nil
	}
}

// decode calls the method `name`, or the one that takes the states too, which keeps them in `states`.
// whole is the input from the position where decode starts.
func decode(target format, name string, whole []byte, args ...any) error {
	v := reflect.ValueOf(target)
	in := make([]reflect.Value, len(args))
	for i, a := range args {
		in[i] = reflect.ValueOf(a)
	}
	states = map[reflect.Type]reflect.Value{}
	m := v.MethodByName(name + "_impl")
	if m.IsValid() {
		for i := len(in); i < m.Type().NumIn(); i++ {
			if t := m.Type().In(i); t.Kind() == reflect.Pointer && t.Elem().Kind() == reflect.Struct {
				states[t] = reflect.New(t.Elem())
				// as the public method does before it calls this one
				if f := states[t].Elem().FieldByName("WholeInput"); f.IsValid() && f.Kind() == reflect.Func {
					f.Set(reflect.ValueOf(wholeBytes(whole)))
				}
			}
		}
		if s, ok := stateArgs(m.Type(), len(in)); ok {
			in = append(in, s...)
		} else {
			m = reflect.Value{}
		}
	}
	if !m.IsValid() {
		m = v.MethodByName(name)
	}
	err, _ := m.Call(in)[0].Interface().(error)
	return err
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
			return decode(target, "DecodeSlice", data, data, &consumed)
		}
		r := bytes.NewReader(data)
		err := decode(target, "Read", data, r)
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
