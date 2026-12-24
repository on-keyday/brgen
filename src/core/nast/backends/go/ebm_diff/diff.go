// nast2go と ebm2go の差分試験の本体 (run.py が registry.go と一緒にこれを組む)。
//
// 同じ宣言を両方の生成器で出し、同じバイト列を decode して、成否・消費した長さ・
// field の値を比べる。decode できた値はそれぞれ Append し、出たバイト列を比べる。
// 往復だけでは見えない誤り (読みと書きが同じ形で間違うもの) を見つけるためのもの。
//
// 入力は種の固定した乱数、短い入力、既存の .dat とその変形、片方が decode できた
// 入力の変形、ゼロ値を encode したもの。結果は 1 宣言 1 行の JSON で標準出力へ。
package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"hash/fnv"
	"io"
	"math"
	"math/rand"
	"os"
	"reflect"
	"runtime/metrics"
	"sort"
	"strings"
	"sync"
	"time"
)

// 生成された型が両方とも持つ口。
type codec interface {
	Decode([]byte) ([]byte, error)
	Append([]byte) ([]byte, error)
}

type reader interface {
	Read(io.Reader) error
}

type entry struct {
	File   string
	Format string
	NewA   func() codec // nast2go
	NewB   func() codec // ebm2go
	Seeds  [][]byte     // 既存の .dat
	Dict   [][]byte     // nast2go の出力が比べている定数 (探索で置く)
}

var registry []entry

// 1 つの入力での片方の結果。
type outcome struct {
	ok       bool
	err      string
	consumed int
	panicked bool
	value    codec
}

func decode(newc func() codec, in []byte) (o outcome) {
	defer func() {
		if r := recover(); r != nil {
			o = outcome{panicked: true, err: fmt.Sprint(r)}
		}
	}()
	v := newc()
	rest, err := v.Decode(in)
	if err != nil {
		return outcome{err: err.Error()}
	}
	return outcome{ok: true, consumed: len(in) - len(rest), value: v}
}

func readAll(newc func() codec, in []byte) (o outcome) {
	defer func() {
		if r := recover(); r != nil {
			o = outcome{panicked: true, err: fmt.Sprint(r)}
		}
	}()
	v := newc()
	rd, ok := v.(reader)
	if !ok {
		return outcome{err: "no Read"}
	}
	br := bytes.NewReader(in)
	if err := rd.Read(br); err != nil {
		return outcome{err: err.Error()}
	}
	return outcome{ok: true, consumed: len(in) - br.Len(), value: v}
}

func appendOf(v codec) (out []byte, err error, panicked bool) {
	defer func() {
		if r := recover(); r != nil {
			out, err, panicked = nil, fmt.Errorf("%v", r), true
		}
	}()
	out, err = v.Append(nil)
	return
}

// ---- field の値の比較 ------------------------------------------------------

// ebm2go の値から名前 name のものを引く。メソッド (getter) が先、無ければ field。
// 腕に無い getter は nil のポインタを返すので、そのときは absent。
func ebmMember(b reflect.Value, name string) (v reflect.Value, absent bool, found bool) {
	pb := b
	if b.Kind() != reflect.Pointer && b.CanAddr() {
		pb = b.Addr()
	}
	if m := pb.MethodByName(name); m.IsValid() && m.Type().NumIn() == 0 && m.Type().NumOut() >= 1 {
		r := safeCall(m)
		if !r.IsValid() {
			return v, true, true
		}
		if r.Kind() == reflect.Pointer || r.Kind() == reflect.Interface {
			if r.IsNil() {
				return v, true, true
			}
			r = r.Elem()
		}
		return r, false, true
	}
	bb := b
	for bb.Kind() == reflect.Pointer {
		if bb.IsNil() {
			return v, true, true
		}
		bb = bb.Elem()
	}
	if bb.Kind() == reflect.Struct {
		if f := bb.FieldByName(name); f.IsValid() {
			return f, false, true
		}
	}
	return v, false, false
}

func safeCall(m reflect.Value) (r reflect.Value) {
	defer func() {
		if recover() != nil {
			r = reflect.Value{}
		}
	}()
	return m.Call(nil)[0]
}

type cmpStat struct {
	compared  int
	unmatched map[string]bool // ebm2go 側で見つからなかった field
	diffs     []string
}

func num(v reflect.Value) (u uint64, f float64, kind byte, ok bool) {
	switch v.Kind() {
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		return uint64(v.Int()), 0, 'i', true
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64, reflect.Uintptr:
		return v.Uint(), 0, 'u', true
	case reflect.Bool:
		if v.Bool() {
			return 1, 0, 'u', true
		}
		return 0, 0, 'u', true
	case reflect.Float32:
		return uint64(math.Float32bits(float32(v.Float()))), 0, 'f', true
	case reflect.Float64:
		return math.Float64bits(v.Float()), 0, 'd', true
	}
	return 0, 0, 0, false
}

func compare(a, b reflect.Value, path string, st *cmpStat) {
	for a.Kind() == reflect.Pointer || a.Kind() == reflect.Interface {
		if a.IsNil() {
			return
		}
		a = a.Elem()
	}
	for b.Kind() == reflect.Pointer || b.Kind() == reflect.Interface {
		if b.IsNil() {
			return
		}
		b = b.Elem()
	}
	if ua, _, ka, ok := num(a); ok {
		ub, _, kb, ok2 := num(b)
		if !ok2 {
			st.diffs = append(st.diffs, fmt.Sprintf("%s: kind %s vs %s", path, a.Kind(), b.Kind()))
			return
		}
		st.compared++
		if ka != kb && (ka == 'f' || ka == 'd' || kb == 'f' || kb == 'd') {
			st.diffs = append(st.diffs, fmt.Sprintf("%s: %v vs %v", path, a.Interface(), b.Interface()))
			return
		}
		// 符号つきは符号拡張した 64 ビットで比べる。幅の違う同じ値は等しい。
		if ua != ub {
			st.diffs = append(st.diffs, fmt.Sprintf("%s: %v vs %v", path, a.Interface(), b.Interface()))
		}
		return
	}
	switch a.Kind() {
	case reflect.Slice, reflect.Array, reflect.String:
		if b.Kind() != reflect.Slice && b.Kind() != reflect.Array && b.Kind() != reflect.String {
			st.diffs = append(st.diffs, fmt.Sprintf("%s: kind %s vs %s", path, a.Kind(), b.Kind()))
			return
		}
		if a.Len() != b.Len() {
			st.compared++
			st.diffs = append(st.diffs, fmt.Sprintf("%s: length %d vs %d", path, a.Len(), b.Len()))
			return
		}
		for i := 0; i < a.Len(); i++ {
			compare(a.Index(i), b.Index(i), fmt.Sprintf("%s[%d]", path, i), st)
		}
		if a.Len() == 0 {
			st.compared++
		}
		return
	case reflect.Struct:
		t := a.Type()
		for i := 0; i < t.NumField(); i++ {
			f := t.Field(i)
			if !f.IsExported() {
				continue
			}
			bv, absent, found := ebmMember(b, f.Name)
			p := path + "." + f.Name
			if !found {
				st.unmatched[p] = true
				continue
			}
			if absent {
				continue
			}
			compare(a.Field(i), bv, p, st)
		}
		return
	}
}

// ---- 入力 ------------------------------------------------------------------

func mutations(rng *rand.Rand, in []byte, n int) [][]byte {
	var out [][]byte
	for i := 0; i < n; i++ {
		b := append([]byte{}, in...)
		switch rng.Intn(5) {
		case 0: // 1 ビット反転
			if len(b) > 0 {
				b[rng.Intn(len(b))] ^= 1 << rng.Intn(8)
			}
		case 1: // 1 バイト置き換え
			if len(b) > 0 {
				b[rng.Intn(len(b))] = byte(rng.Intn(256))
			}
		case 2: // 切り詰め
			if len(b) > 0 {
				b = b[:rng.Intn(len(b))]
			}
		case 3: // 後ろに足す
			for k := rng.Intn(4) + 1; k > 0; k-- {
				b = append(b, byte(rng.Intn(256)))
			}
		case 4: // 1 バイト挿入
			p := rng.Intn(len(b) + 1)
			b = append(b[:p], append([]byte{byte(rng.Intn(256))}, b[p:]...)...)
		}
		out = append(out, b)
	}
	return out
}

type result struct {
	Index           int      `json:"index"`
	Aborted         string   `json:"aborted,omitempty"`
	File            string   `json:"file"`
	Format          string   `json:"format"`
	Inputs          int      `json:"inputs"`
	BothOK          int      `json:"both_ok"`
	OnlyNast        int      `json:"only_nast"`
	OnlyEbm         int      `json:"only_ebm"`
	ConsumedDiff    int      `json:"consumed_diff"`
	ValueDiff       int      `json:"value_diff"`
	EncodeDiff      int      `json:"encode_diff"`
	ReadDiff        int      `json:"read_diff"`
	ReadSelfNast    int      `json:"read_self_nast"`
	ReadSelfEbm     int      `json:"read_self_ebm"`
	PanicNast       int      `json:"panic_nast"`
	PanicEbm        int      `json:"panic_ebm"`
	FieldsCompared  int      `json:"fields_compared"`
	UnmatchedFields []string `json:"unmatched_fields,omitempty"`
	Examples        []string `json:"examples,omitempty"`
	// 出どころ別の入力数と両方が decode できた数 (base / zero-* / gen-*)
	Origins map[string]*originStat `json:"origins,omitempty"`
	cur     string
	perKind map[string]int
}

type originStat struct {
	Inputs int `json:"inputs"`
	BothOK int `json:"both_ok"`
}

func (r *result) origin(name string) *originStat {
	if r.Origins == nil {
		r.Origins = map[string]*originStat{}
	}
	o := r.Origins[name]
	if o == nil {
		o = &originStat{}
		r.Origins[name] = o
	}
	r.cur = name
	return o
}

// 長い入力は先頭だけ (wasm の .dat は 1.6 MB ある)。
func short(in []byte) string {
	if len(in) > 128 {
		return fmt.Sprintf("%x...(%d bytes)", in[:128], len(in))
	}
	return fmt.Sprintf("%x", in)
}

// 例は種類ごとに 2 つまで (1 種類で埋まると他の種類の例が残らない)。
func (r *result) example(kind string, in []byte, detail string) {
	if r.perKind == nil {
		r.perKind = map[string]int{}
	}
	if r.perKind[kind] < 2 {
		r.perKind[kind]++
		r.Examples = append(r.Examples, fmt.Sprintf("%s from=%s in=%s %s", kind, r.cur, short(in), detail))
	}
}

var side = [2]string{"nast", "ebm"}

func runEntry(e entry, seed int64, nrandom, ngen int) result {
	h := fnv.New64a()
	h.Write([]byte(e.File + "/" + e.Format))
	rng := rand.New(rand.NewSource(seed ^ int64(h.Sum64())))
	r := result{File: e.File, Format: e.Format}
	st := cmpStat{unmatched: map[string]bool{}}

	// 入力ごとに出どころを持つ。片方の encode から来た入力は、その側の誤りを
	// 含みうるので、結果を出どころ別にも数える。
	var inputs [][]byte
	var origins []string
	origin := "base"
	add := func(b []byte) {
		inputs = append(inputs, b)
		origins = append(origins, origin)
	}
	for n := 0; n <= 4; n++ { // 短い入力
		add(make([]byte, n))
		b := make([]byte, n)
		for i := range b {
			b[i] = 0xff
		}
		add(b)
	}
	for i := 0; i < nrandom; i++ {
		b := make([]byte, rng.Intn(65))
		rng.Read(b)
		add(b)
	}
	for _, s := range e.Seeds {
		add(s)
		// 途中で切ったもの。大きな .dat (wasm は 1.6 MB) で全部の長さを試すと
		// 終わらないので、先頭の 16 通りと、残りを等間隔に 48 通り。
		for k := 0; k < len(s) && k < 16; k++ {
			add(s[:k])
		}
		if len(s) > 16 {
			for j := 0; j < 48; j++ {
				add(s[:16+(len(s)-16)*j/48])
			}
		}
		for _, m := range mutations(rng, s, 64) {
			add(m)
		}
	}
	for k, nc := range []func() codec{e.NewA, e.NewB} { // ゼロ値を encode したもの
		origin = "zero-" + side[k]
		at("append-zero", nil)
		if out, err, p := appendOf(nc()); err == nil && !p {
			add(out)
			for _, m := range mutations(rng, out, 32) {
				add(m)
			}
		}
	}
	// 乱数で埋めた値を encode したもの (magic や長さの整合で乱数のバイト列が
	// 通らない宣言のため)。nast は field、ebm は field と Set* で埋める。
	for k, nc := range []func() codec{e.NewA, e.NewB} {
		origin = "gen-" + side[k]
		seen := map[string]bool{}
		got := 0
		for try := 0; try < ngen*8 && got < ngen; try++ {
			at("append-gen-"+side[k], nil)
			out, ok := genEncode(nc, rng)
			if !ok || seen[string(out)] {
				continue
			}
			seen[string(out)] = true
			got++
			add(out)
			for _, m := range mutations(rng, out, 2) {
				add(m)
			}
		}
	}
	grown := 0
	searched := false
	for i := 0; ; i++ {
		if i == len(inputs) {
			// 両方が通った入力が少なければ、片方の decode を手がかりに入力を探す。
			// 探した側の誤りが種に入りうるので出どころを search-<側> にする。
			if searched || ngen == 0 || r.BothOK*20 >= r.Inputs {
				break
			}
			searched = true
			for k, nc := range []func() codec{e.NewA, e.NewB} {
				origin = "search-" + side[k]
				at("search-"+side[k], nil)
				for _, f := range search(nc, rng, e.Dict, 4000, ngen/2) {
					add(f)
					for _, m := range mutations(rng, f, 2) {
						add(m)
					}
				}
			}
			if i == len(inputs) {
				break
			}
		}
		in := inputs[i]
		r.Inputs++
		at("decode-nast", in)
		a := decode(e.NewA, in)
		at("decode-ebm", in)
		b := decode(e.NewB, in)
		if a.panicked {
			r.PanicNast++
			r.example("panic-nast", in, a.err)
		}
		if b.panicked {
			r.PanicEbm++
			r.example("panic-ebm", in, b.err)
		}
		from := origins[i]
		ost := r.origin(from)
		ost.Inputs++
		if a.ok && b.ok {
			ost.BothOK++
		}
		if (a.ok || b.ok) && grown < 256 { // 片方でも通った入力の近くを掘る
			for _, m := range mutations(rng, in, 4) {
				inputs = append(inputs, m)
				origins = append(origins, from)
				grown++
			}
		}
		switch {
		case a.ok && b.ok:
			r.BothOK++
			if a.consumed != b.consumed {
				r.ConsumedDiff++
				r.example("consumed", in, fmt.Sprintf("nast=%d ebm=%d", a.consumed, b.consumed))
			}
			before := len(st.diffs)
			compare(reflect.ValueOf(a.value), reflect.ValueOf(b.value), e.Format, &st)
			if len(st.diffs) > before {
				r.ValueDiff++
				r.example("value", in, strings.Join(st.diffs[before:min(len(st.diffs), before+3)], "; "))
			}
			at("append-nast", in)
			oa, ea, pa := appendOf(a.value)
			at("append-ebm", in)
			ob, eb, pb := appendOf(b.value)
			if pa {
				r.PanicNast++
			}
			if pb {
				r.PanicEbm++
			}
			if (ea == nil) != (eb == nil) || (ea == nil && !bytes.Equal(oa, ob)) {
				r.EncodeDiff++
				r.example("encode", in, fmt.Sprintf("nast=%x (%v) ebm=%x (%v)", oa, ea, ob, eb))
			}
		case a.ok && !a.panicked && !b.panicked:
			r.OnlyNast++
			r.example("only-nast", in, "ebm: "+b.err)
		case b.ok && !a.panicked && !b.panicked:
			r.OnlyEbm++
			r.example("only-ebm", in, "nast: "+a.err)
		}
		// reader の口: 成否と消費した長さ
		at("read-nast", in)
		ra := readAll(e.NewA, in)
		at("read-ebm", in)
		rb := readAll(e.NewB, in)
		// Read と同じ側の Decode が食い違うものは、その側の誤り
		if ra.err != "no Read" && !ra.panicked && !a.panicked && (ra.ok != a.ok || (ra.ok && ra.consumed != a.consumed)) {
			r.ReadSelfNast++
			r.example("read-self-nast", in, fmt.Sprintf("read=%v/%d (%s) decode=%v/%d (%s)", ra.ok, ra.consumed, ra.err, a.ok, a.consumed, a.err))
		}
		if rb.err != "no Read" && !rb.panicked && !b.panicked && (rb.ok != b.ok || (rb.ok && rb.consumed != b.consumed)) {
			r.ReadSelfEbm++
			r.example("read-self-ebm", in, fmt.Sprintf("read=%v/%d (%s) decode=%v/%d (%s)", rb.ok, rb.consumed, rb.err, b.ok, b.consumed, b.err))
		}
		if ra.err != "no Read" && rb.err != "no Read" && !ra.panicked && !rb.panicked {
			if ra.ok != rb.ok || (ra.ok && ra.consumed != rb.consumed) {
				r.ReadDiff++
				r.example("read", in, fmt.Sprintf("nast=%v/%d (%s) ebm=%v/%d (%s)", ra.ok, ra.consumed, ra.err, rb.ok, rb.consumed, rb.err))
			}
		}
	}
	r.FieldsCompared = st.compared
	for k := range st.unmatched {
		r.UnmatchedFields = append(r.UnmatchedFields, k)
	}
	sort.Strings(r.UnmatchedFields)
	return r
}

// ---- 乱数で埋めた値 --------------------------------------------------------

// -generr: 乱数で埋めた値の encode が失敗した理由を数えて標準エラーへ (種の
// 作り方を直すための手がかり)。
var genErrs map[string]int

func genEncode(nc func() codec, rng *rand.Rand) (out []byte, ok bool) {
	defer func() {
		if r := recover(); r != nil {
			out, ok = nil, false
			if genErrs != nil {
				genErrs[fmt.Sprint("panic: ", r)]++
			}
		}
	}()
	v := nc()
	fill(reflect.ValueOf(v), rng, 0)
	out, err := v.Append(nil)
	if err != nil && genErrs != nil {
		genErrs[err.Error()]++
	}
	return out, err == nil
}

// 整数は小さい値に寄せる (長さや数の field が多く、大きいと整合が取れない)。
func randUint(rng *rand.Rand, bits int) uint64 {
	switch rng.Intn(4) {
	case 0, 1:
		return uint64(rng.Intn(4))
	case 2:
		return uint64(rng.Intn(256))
	}
	x := rng.Uint64()
	if bits < 64 {
		x &= 1<<bits - 1
	}
	return x
}

func fill(v reflect.Value, rng *rand.Rand, depth int) {
	if depth > 6 {
		return
	}
	switch v.Kind() {
	case reflect.Pointer:
		if v.IsNil() {
			if !v.CanSet() || rng.Intn(2) == 0 {
				return
			}
			v.Set(reflect.New(v.Type().Elem()))
		}
		fill(v.Elem(), rng, depth+1)
		if v.Elem().Kind() == reflect.Struct {
			callSetters(v, rng, depth)
		}
	case reflect.Struct:
		for i := 0; i < v.NumField(); i++ {
			if f := v.Field(i); f.CanSet() {
				fill(f, rng, depth+1)
			}
		}
		if v.CanAddr() {
			callSetters(v.Addr(), rng, depth)
		}
	case reflect.Bool:
		v.SetBool(rng.Intn(2) == 0)
	case reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64:
		x := int64(randUint(rng, v.Type().Bits()))
		if rng.Intn(8) == 0 {
			x = -x
		}
		v.SetInt(x)
	case reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64, reflect.Uintptr:
		v.SetUint(randUint(rng, v.Type().Bits()))
	case reflect.Float32, reflect.Float64:
		v.SetFloat(float64(rng.Intn(1000)) / 8)
	case reflect.String:
		b := make([]byte, rng.Intn(6))
		for i := range b {
			b[i] = byte('a' + rng.Intn(26))
		}
		v.SetString(string(b))
	case reflect.Slice:
		n := rng.Intn(4)
		if v.Type().Elem().Kind() == reflect.Uint8 {
			n = rng.Intn(9)
		}
		s := reflect.MakeSlice(v.Type(), n, n)
		for i := 0; i < n; i++ {
			fill(s.Index(i), rng, depth+1)
		}
		v.Set(s)
	case reflect.Array:
		for i := 0; i < v.Len(); i++ {
			fill(v.Index(i), rng, depth+1)
		}
	}
}

// ebm2go の値は field の多くが Set* の向こうにある。引数 1 つの Set* を乱数で呼ぶ。
func callSetters(p reflect.Value, rng *rand.Rand, depth int) {
	t := p.Type()
	for i := 0; i < t.NumMethod(); i++ {
		m := t.Method(i)
		if !strings.HasPrefix(m.Name, "Set") || m.Type.NumIn() != 2 {
			continue
		}
		arg := reflect.New(m.Type.In(1)).Elem()
		fill(arg, rng, depth+1)
		func() {
			defer func() { recover() }()
			p.Method(i).Call([]reflect.Value{arg})
		}()
	}
}

// ---- decode の進み具合を手がかりにした探索 -----------------------------------
//
// 両方の生成器の DecodeSlice(buf, off) は失敗しても off を読めたところまで進める。
// off が伸びる変更を残していけば、magic や長さの整合を 1 つずつ越えられる。

type sliceDecoder interface {
	DecodeSlice([]byte, *int) error
}

func progress(nc func() codec, in []byte) (p int, ok bool) {
	defer func() {
		if r := recover(); r != nil {
			p, ok = -1, false
		}
	}()
	sd, is := nc().(sliceDecoder)
	if !is {
		return -1, false
	}
	off := 0
	err := sd.DecodeSlice(in, &off)
	return off, err == nil
}

// pos に tok を書く (足りなければ伸ばす)。
func place(in []byte, pos int, tok []byte) []byte {
	if pos < 0 {
		pos = 0
	}
	if pos > len(in) {
		pos = len(in)
	}
	out := append([]byte{}, in...)
	for len(out) < pos+len(tok) {
		out = append(out, 0)
	}
	copy(out[pos:], tok)
	return out
}

func search(nc func() codec, rng *rand.Rand, dict [][]byte, budget, want int) [][]byte {
	var found [][]byte
	seen := map[string]bool{}
	cur := []byte{}
	best, _ := progress(nc, cur)
	if best < 0 {
		return nil
	}
	for step := 0; step < budget && len(found) < want; step++ {
		c := cur
		switch k := rng.Intn(10); {
		case k < 3: // 後ろに足す
			n := 1 + rng.Intn(16)
			if rng.Intn(4) == 0 {
				n = 64 + rng.Intn(512)
			}
			c = append(append([]byte{}, cur...), make([]byte, n)...)
			if rng.Intn(2) == 0 {
				rng.Read(c[len(cur):])
			}
		case k < 7 && len(dict) > 0: // 辞書の定数を、止まった位置の直前か直後に
			t := dict[rng.Intn(len(dict))]
			if rng.Intn(2) == 0 {
				c = place(cur, best-len(t), t)
			} else {
				c = place(cur, best, t)
			}
		default: // 止まった位置の近くを変える
			c = append([]byte{}, cur...)
			if len(c) > 0 {
				p := best - 8 + rng.Intn(16)
				p = max(0, min(len(c)-1, p))
				if rng.Intn(2) == 0 {
					c[p] = byte(rng.Intn(4))
				} else {
					c[p] = byte(rng.Intn(256))
				}
			}
		}
		p, ok := progress(nc, c)
		if ok {
			if !seen[string(c)] {
				seen[string(c)] = true
				found = append(found, c)
			}
			cur = []byte{} // 別の入力を探し直す
			best, _ = progress(nc, cur)
			continue
		}
		if p > best || (p == best && rng.Intn(8) == 0) {
			cur, best = c, p
		}
	}
	return found
}

// ---- 見張り ---------------------------------------------------------------
//
// 生成された code が止まらない・memory を食い尽くす場合に備え、いま何をしているか
// を覚えておき、1 宣言に時間がかかりすぎたり heap が大きすぎたら、それを標準エラーに
// "ABORT <index> <phase>" と書いて終わる。run.py はその宣言を abort として記録し、
// 次から再開する。recover できない落ち方 (out of memory など) は -trace で再実行して
// 最後の phase を拾う。

var (
	watchMu    sync.Mutex
	watchPhase string
	watchIndex int
	watchStart time.Time
	trace      bool
)

func at(kind string, in []byte) {
	p := kind + " in=" + short(in)
	watchMu.Lock()
	watchPhase = p
	watchMu.Unlock()
	if trace {
		fmt.Fprintln(os.Stderr, "TRACE", p)
	}
}

func startEntry(i int) {
	watchMu.Lock()
	watchIndex, watchStart, watchPhase = i, time.Now(), ""
	watchMu.Unlock()
}

func watchdog(limit time.Duration, heapLimit uint64) {
	sample := []metrics.Sample{{Name: "/memory/classes/heap/objects:bytes"}}
	for range time.Tick(50 * time.Millisecond) {
		metrics.Read(sample)
		heap := sample[0].Value.Uint64()
		watchMu.Lock()
		why := ""
		if time.Since(watchStart) > limit {
			why = "timeout"
		} else if heap > heapLimit {
			why = fmt.Sprintf("heap %d MiB", heap>>20)
		}
		if why != "" {
			fmt.Fprintf(os.Stderr, "ABORT %d %s: %s\n", watchIndex, why, watchPhase)
			os.Exit(3)
		}
		watchMu.Unlock()
	}
}

func main() {
	seed := flag.Int64("seed", 1, "random seed")
	nrandom := flag.Int("random", 300, "random inputs per declaration")
	ngen := flag.Int("gen", 32, "inputs per side made by encoding randomly filled values")
	only := flag.String("only", "", "run only declarations whose file/format contains this")
	start := flag.Int("start", 0, "first registry index to run")
	one := flag.Int("entry", -1, "run only this registry index")
	limit := flag.Duration("limit", 60*time.Second, "time limit per declaration")
	heapMiB := flag.Uint64("heap", 2048, "heap limit in MiB")
	flag.BoolVar(&trace, "trace", false, "print each phase to stderr")
	generr := flag.Bool("generr", false, "print why encoding randomly filled values failed")
	flag.Parse()
	startEntry(*start)
	go watchdog(*limit, *heapMiB<<20)
	enc := json.NewEncoder(os.Stdout)
	for i := *start; i < len(registry); i++ {
		e := registry[i]
		if *one >= 0 && i != *one {
			continue
		}
		if *only != "" && !strings.Contains(e.File+"/"+e.Format, *only) {
			continue
		}
		startEntry(i)
		if *generr {
			genErrs = map[string]int{}
		}
		r := runEntry(e, *seed, *nrandom, *ngen)
		if *generr {
			for k, n := range genErrs {
				fmt.Fprintf(os.Stderr, "GENERR %s:%s %d %s\n", e.File, e.Format, n, k)
			}
		}
		r.Index = i
		enc.Encode(r)
	}
}
