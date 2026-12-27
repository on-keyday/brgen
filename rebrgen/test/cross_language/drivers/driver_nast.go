// Driver of the cross language test for nast2go. See ../README.md for the protocol.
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
	"runtime"
	"strconv"
	"strings"
)

type format interface {
	Read(io.Reader) error
	Write(io.Writer) error
	DecodeSlice([]byte, *int) error
	Append([]byte) ([]byte, error)
	EncodedSize() (int, error)
}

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

// members puts the fields of v into out. An interface is the variant of a union: its fields
// belong to the parent, as in the other languages.
func members(v reflect.Value, out map[string]any) {
	t := v.Type()
	for i := 0; i < t.NumField(); i++ {
		f := v.Field(i)
		if !t.Field(i).IsExported() {
			continue
		}
		if f.Kind() == reflect.Interface {
			if !f.IsNil() {
				members(f.Elem().Elem(), out)
			}
			continue
		}
		if f.Kind() == reflect.Struct && f.NumField() > 0 && f.Type().Field(0).Name == "Arm" && f.Field(0).Type().Name() == t.Name()+"_Arm" {
			// --union noheap: every variant is there, and Arm n says that the n-th is in use
			if arm := int(f.Field(0).Uint()); arm != 0 {
				members(f.Field(arm), out)
			}
			continue
		}
		if d := dump(f); d != nil {
			out[t.Field(i).Name] = d
		}
	}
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
	if target == nil {
		res.S = "refused"
		return
	}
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
			if out, err = target.Append(nil); err != nil {
				return err
			}
			if len(out) != size {
				return fmt.Errorf("EncodedSize gives %d but Append wrote %d", size, len(out))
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
