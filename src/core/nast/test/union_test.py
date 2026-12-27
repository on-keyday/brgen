#!/usr/bin/env python3
"""分岐の中の field の値の形を、nast2go / nast2ts の生成した code で確かめる。

    python union_test.py go <nast2go> <unions.bgn>
    python union_test.py ts <nast2ts> <unions.bgn>

各入力で、読んだ値、書き戻した byte 列、数えるだけの口の長さ。書く口は、条件の選ぶ腕と
違う値、在るはずの field の無い値、腕の幅に入らない整数を断ること。number / bigint の
どちらで生成しても、値の形 (どれが `$kind` か) は変わらない。

Go は interface と noheap の両方。腕の型、accessor、setter、`config.go.union` の選び方。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

# (format, byte 列, 値)。bytes は {"hex": ...}、bigint で変わる整数は {"int": ...}
TS_VALUES = [
    ("Opt", "00", {"kind": 0, "$kind": "End"}),
    ("Opt", "02040102", {"kind": 2, "$kind": "Mss", "len": 4, "mss": 0x102}),
    ("Opt", "030002aabb", {"kind": 3, "$kind": "Wide", "len": 2, "data": {"hex": "aabb"}}),
    ("Opt", "0507", {"kind": 5, "$kind": "Default", "len": 7}),
    ("Opt", "08ffee", {"kind": 8, "$kind": "..", "rest": {"hex": "ffee"}}),
    ("Ws", "02aabb", {"flag": 0, "plen": 2, "$kind": None, "body": {"hex": "aabb"}}),
    ("Ws", "fe0001ccddaa", {"flag": 1, "plen": 126, "$kind": "126", "ext": 1, "key": {"hex": "ccdd"}, "body": {"hex": "aa"}}),
    ("Ws", "7f0000000000000001aa", {"flag": 0, "plen": 127, "$kind": "127", "ext": {"int": 1}, "body": {"hex": "aa"}}),
    ("Flat", "010001aa", {"t": 1, "len": 1, "data": {"hex": "aa"}}),
    ("Flat", "0001aa", {"t": 0, "len": 1, "data": {"hex": "aa"}}),
    ("FlatWide", "00ff", {"t": 0, "n": {"int": 255}}),
    ("FlatWide", "01fffe", {"t": 1, "n": {"int": -2}}),
    ("FlatWide", "020000000000000005", {"t": 2, "n": {"int": 5}}),
    ("Nested", "010000070009", {"a": 1, "b": 0, "c": 0, "$kind": "1", "$kind_b": "0", "p": 7, "$kind_c": "..", "u": 9}),
    ("Nested", "01020200070809", {"a": 1, "b": 2, "c": 2, "$kind": "1", "$kind_b": "1..=3", "q": 7, "$kind_c": "c > 1", "s": 8, "t": 9}),
    ("Nested", "010400000a", {"a": 1, "b": 4, "c": 0, "$kind": "1", "$kind_b": None, "$kind_c": "..", "u": 10}),
    ("Nested", "02010005000a", {"a": 2, "b": 1, "c": 0, "$kind": "2", "r": 5, "$kind_c": "..", "u": 10}),
    ("Nested", "030000000b", {"a": 3, "b": 0, "c": 0, "$kind": None, "$kind_c": "..", "u": 11}),
    ("Names", "0107", {"c": 1, "$kind": "open", "x": 7}),
    ("Names", "020007", {"c": 2, "$kind": "2", "x": 7}),
    ("Names", "030708", {"c": 3, "$kind": "Arm", "y": {"hex": "0708"}}),
    ("Names", "0507", {"c": 5, "$kind": "Default", "x": 7}),
    ("Names", "0907", {"c": 9, "$kind": "..", "z": 7}),
    ("Padded", "0005", {"pad": 0, "data": 5}),
    ("Padded", "010205aabb", {"pad": 1, "pad_len": 2, "data": 5, "padding": {"hex": "aabb"}}),
    ("Mixed", "0007", {"k": 0, "$kind": "k == 0", "v": 7}),
    ("Mixed", "010708", {"k": 1, "$kind": "..", "v": {"hex": "0708"}}),
    ("Uses", "010a020403040304", {"w": {"flag": 0, "plen": 1, "$kind": None, "body": {"hex": "0a"}}, "o": {"kind": 2, "$kind": "Mss", "len": 4, "mss": 0x304}, "same": 0x304}),
]
# (format, 元の byte 列, 値の直し方 (JS)、error の一部)
TS_REFUSED = [
    ("Opt", "02040102", "v.$kind = 'Wide'", '$kind is "Wide", but the other fields select "Mss"'),
    ("Opt", "02040102", "v.kind = 0", '$kind is "Mss", but the other fields select "End"'),
    ("Opt", "02040102", "delete v.$kind", 'but the other fields select "Mss"'),
    ("Opt", "00", "v.kind = 9", "nine"),
    ("Ws", "02aabb", "v.plen = 126", '$kind is null, but the other fields select "126"'),
    ("Ws", "fe0001ccddaa", "delete v.key", "key is missing, but the other fields say that it is present"),
    ("Ws", "fe0001ccddaa", "v.flag = 0", "key is set, but the other fields say that it is absent"),
    ("Nested", "010000070009", "v.b = 1", '$kind_b is "0", but the other fields select "1..=3"'),
    ("Nested", "010000070009", "v.a = 2", '$kind is "1", but the other fields select "2"'),
    ("Uses", "010a020403040304", "delete v.same", "same is missing"),
    ("Flat", "0001aa", "v.len = 256; v.data = new Uint8Array(256)", "len does not fit in u8"),
    ("FlatWide", "00ff", "v.n = int(256)", "n does not fit in u8"),
    ("FlatWide", "00ff", "v.n = int(-1)", "n does not fit in u8"),
    ("FlatWide", "01fffe", "v.n = int(32768)", "n does not fit in i16"),
    ("FlatWide", "01fffe", "v.n = int(-32769)", "n does not fit in i16"),
]

TS_MAIN = """import * as gen from './gen.ts';
import { readFileSync } from 'node:fs';
type Any = any;
const input = JSON.parse(readFileSync(0, 'utf-8'));
const mod = gen as Any;
const hex = (b: Uint8Array) => Buffer.from(b).toString('hex');
const int = (n: number): Any => (input.bigint ? BigInt(n) : n);
const plain = (v: Any): Any => {
    if (typeof v === 'bigint') { return { int: Number(v) }; }
    if (v instanceof Uint8Array) { return { hex: hex(v) }; }
    if (v && typeof v === 'object') { return Object.fromEntries(Object.entries(v).map(([k, x]) => [k, plain(x)])); }
    return v;
};
const message = (f: () => unknown) => {
    try { f(); return ''; }
    catch (e) { return String(e); }
};
const out = { values: [] as Any[], refused: [] as Any[] };
for (const [name, data] of input.values) {
    const v = mod[`decode${name}Exact`](Buffer.from(data, 'hex'));
    out.values.push([plain(v), hex(mod[`encode${name}`](v)), mod[`encodedSize${name}`](v)]);
}
for (const [name, data, change] of input.refused) {
    const v = mod[`decode${name}Exact`](Buffer.from(data, 'hex'));
    new Function('v', 'int', change)(v, int);
    out.refused.push([message(() => mod[`encode${name}`](v)), message(() => mod[`encodedSize${name}`](v))]);
}
console.log(JSON.stringify(out));
"""


def matches(want, got, big):
    """{"int": n} は、bigint で生成した時だけ bigint。"""
    if isinstance(want, dict) and set(want) == {"int"}:
        return got == (want if big else want["int"])
    if isinstance(want, dict) and isinstance(got, dict):
        return want.keys() == got.keys() and all(matches(want[k], got[k], big) for k in want)
    return want == got


def check_ts(tool, source, big):
    problems = []
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / "gen.ts")] + (["--use-bigint"] if big else []), capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            return ["a format was not generated:\n" + r.stderr]
        (d / "main.ts").write_text(TS_MAIN, encoding="utf-8")
        payload = json.dumps({"bigint": big, "values": [v[:2] for v in TS_VALUES], "refused": [r[:3] for r in TS_REFUSED]})
        r = subprocess.run(["node", str(d / "main.ts")], input=payload, capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            return [r.stderr]
    out = json.loads(r.stdout)
    for (name, data, want), (value, encoded, size) in zip(TS_VALUES, out["values"], strict=True):
        if not matches(want, value, big):
            problems.append(f"{name} {data}: value {value}, want {want}")
        if encoded != data or size * 2 != len(data):
            problems.append(f"{name} {data}: encoded {encoded}, size {size}")
    for (name, data, change, want), errors in zip(TS_REFUSED, out["refused"], strict=True):
        for what, got in zip(("encode", "encodedSize"), errors, strict=True):
            if want not in got:
                problems.append(f"{what} of {name} {data} with {change}: {got or 'accepted'}, want {want}")
    return problems


# どちらの形でも同じ code: accessor と setter だけを使う。@HOLD@ は形ごとの組み立て方
GO_MAIN = """package main

import (
	"bytes"
	"encoding/hex"
	"fmt"
	"io"
	"strings"
)

var problems int

func check(ok bool, format string, args ...any) {
	if !ok {
		problems++
		fmt.Printf(format+"\\n", args...)
	}
}

type codec interface {
	DecodeSlice(buf []byte, off *int) error
	Read(r io.Reader) error
	Append(out []byte) ([]byte, error)
	EncodedSize() (int, error)
}

func decode[T codec](v T, data string) T {
	b, _ := hex.DecodeString(data)
	off := 0
	err := v.DecodeSlice(b, &off)
	check(err == nil && off == len(b), "%T %s: decoded %d bytes, %v", v, data, off, err)
	return v
}

func encodes(v codec, data string) {
	out, err := v.Append(nil)
	check(err == nil && hex.EncodeToString(out) == data, "%T %s: encoded %x, %v", v, data, out, err)
	n, err := v.EncodedSize()
	check(err == nil && n*2 == len(data), "%T %s: size %d, %v", v, data, n, err)
}

func round[T codec](v T, data string) T {
	b, _ := hex.DecodeString(data)
	err := v.Read(bytes.NewReader(b))
	check(err == nil, "%T %s: Read: %v", v, data, err)
	encodes(v, data)
	decode(v, data)
	encodes(v, data)
	return v
}

func refused(what string, v codec, want string) {
	_, err := v.Append(nil)
	check(err != nil && strings.Contains(err.Error(), want), "%s: Append returned %v, want %q", what, err, want)
	_, err = v.EncodedSize()
	check(err != nil && strings.Contains(err.Error(), want), "%s: EncodedSize returned %v, want %q", what, err, want)
}

func is[T comparable](what string, v T, ok bool, want T) {
	check(ok && v == want, "%s: got %v %v, want %v", what, v, ok, want)
}

func main() {
@ROUND@
	o := round(&Opt{}, "02040102")
	n, ok := o.Len()
	is[uint16]("Opt.Len", n, ok, 4)
	m, ok := o.Mss()
	is[uint16]("Opt.Mss", m, ok, 0x102)
	_, ok = o.Data()
	check(!ok, "Opt.Data is present in the case Mss")
	check(!o.SetLen(256), "SetLen(256) fits in u8")
	check(!o.SetRest(nil), "SetRest works in the case Mss")
	check(o.SetMss(9), "SetMss failed")
	m, ok = o.Mss()
	is[uint16]("Opt.Mss after SetMss", m, ok, 9)
	o.Kind = KindWide
	refused("Opt with another kind", o, "Opt_Variant is not Opt_Wide, which the other fields select")
	o.Kind = 9
	refused("Opt nine", o, "nine")

	w := round(&Ws{}, "fe0001ccddaa")
	e, ok := w.Ext()
	is[uint64]("Ws.Ext", e, ok, 1)
	check(!w.SetExt(65536) && w.SetExt(1), "SetExt does not follow u16")
	k, ok := w.Key()
	is("Ws.Key", k, ok, [2]uint8{0xcc, 0xdd})
	w.Flag = 0
	refused("Ws without the flag", w, "Ws_Variant_Flag is set, but the other fields say that no case applies")
	// 前の値の腕が残らない
	decode(w, "02aabb")
	_, ok = w.Ext()
	check(!ok, "Ws.Ext is left from the previous value")
	w.Plen = 126
	refused("Ws without ext", w, "Ws_Variant is not Ws_126, which the other fields select")

	// 長さの違う固定長の配列はスライスで読む。長さの違う値は入らない
	a := round(&Names{}, "030708")
	y, ok := a.Y()
	check(ok && bytes.Equal(y, []byte{7, 8}), "Names.Y: %v %v", y, ok)
	check(!a.SetY(make([]byte, 4)) && a.SetY([]byte{1, 2}), "SetY does not follow [2]u8")
	encodes(a, "030102")

	s := round(&Nested{}, "01020200070809")
	q, ok := s.Q()
	is[uint16]("Nested.Q", q, ok, 7)
	_, ok = s.P()
	check(!ok, "Nested.P is present in the case b == 2")

	v := &Opt{Kind: KindMss}
@HOLD@
	encodes(v, "02040506")
@NIL@
	// 型の無い accessor: Mixed の v と FlatWide の n は、腕によって 1 つの型にできない
	var x any = &Mixed{}
	_, ok = x.(interface{ SetV([]uint8) bool })
	check(!ok, "Mixed has an accessor for v")
	fmt.Println(problems, "problems")
}
"""
GO_HOLD = {
    "interface": "\tv.Variant = &Opt_Mss{Len: 4, Mss: 0x506}",
    "noheap": "\tv.Variant.Arm = Opt_Arm_Mss\n\tv.Variant.Mss = Opt_Mss{Len: 4, Mss: 0x506}",
}

# 腕の型だけがあって指す物の無い値。腕が無いのと同じで、encode は断り、accessor は false
GO_NIL = {
    "interface": """	v.Variant = (*Opt_Mss)(nil)
	refused("Opt with a nil arm", v, "Opt_Variant is not Opt_Mss, which the other fields select")
	_, ok = v.Mss()
	check(!ok && !v.SetMss(1), "Opt.Mss is present in a nil arm")
	nested := &Nested{A: 1, B: 2, C: 2, Variant: (*Nested_1)(nil)}
	refused("Nested with a nil arm", nested, "Nested_Variant is not Nested_1, which the other fields select")
	_, ok = nested.Q()
	check(!ok && !nested.SetQ(1), "Nested.Q is present in a nil arm")""",
    "noheap": "",
}

# (.bgn の前と中に足す行、flag、結果。None は既定の形、error は文の一部)
GO_MODES = [
    ("", "", [], "interface"),
    ("", "", ["--union", "noheap"], "noheap"),
    ('config.go.union = "noheap"\n', "", [], "noheap"),
    ('config.go.union = "noheap"\n', '    config.go.union = "interface"\n', [], "interface"),
    ('config.go.union = "interface"\n', "", ["--union", "noheap"], "interface"),
    ("", '    config.go.union = "noheap"\n', [], "noheap"),
    ("", '    config.go.union = "heap"\n', [], 'unknown value "heap" for config.go.union; use "interface" or "noheap"'),
    ('config.go.union = "noheap"\nconfig.go.union = "noheap"\n', "", [], "config.go.union is set twice in the same place"),
    ("", "    if a == 0:\n        config.go.union = \"noheap\"\n", [], "config.go.union must be written directly in a format or at the top of the file"),
    ("", "    config.go.union = 1\n", [], "config.go.union must be a string"),
    ("", "", ["--union", "heap"], 'unknown value "heap" for --union'),
]


def check_go(tool, source, mode):
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / "gen.go"), "--package", "main", "--union", mode], capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            return ["a format was not generated:\n" + r.stderr]
        (d / "go.mod").write_text("module unions\n\ngo 1.22\n")
        rounds = "".join(f'\tround(&{name}{{}}, "{data}")\n' for name, data, _ in TS_VALUES)
        (d / "main.go").write_text(GO_MAIN.replace("@ROUND@", rounds).replace("@HOLD@", GO_HOLD[mode]).replace("@NIL@", GO_NIL[mode]), encoding="utf-8")
        r = subprocess.run(["go", "run", "."], cwd=d, capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            return [r.stdout + r.stderr]
        return r.stdout.splitlines()[:-1]


def check_go_modes(tool):
    problems = []
    with tempfile.TemporaryDirectory() as tmp:
        source = pathlib.Path(tmp) / "a.bgn"
        for top, inner, flags, want in GO_MODES:
            # 入れ子の format は外側の指定を引き継ぐ
            source.write_text(top + "format A:\n    a :u8\n" + inner + "    format B:\n        b :u8\n        if b == 1:\n            c :u8\n    x :B\n", encoding="utf-8")
            r = subprocess.run([str(tool), "-i", str(source), *flags], capture_output=True, text=True, encoding="utf-8")
            if want in GO_HOLD:
                got = "noheap" if "type B_Variant struct" in r.stdout else "interface" if "type B_Variant interface" in r.stdout else r.stderr
                if got != want:
                    problems.append(f"{top!r} {inner!r} {flags}: {got}, want {want}")
            elif r.returncode == 0 or want not in r.stderr:
                problems.append(f"{top!r} {inner!r} {flags}: {r.returncode} {r.stderr}, want {want}")
        source.write_text("enum E:\n    :u8\n    open\n    Open\nformat A:\n    e :E\n", encoding="utf-8")
        r = subprocess.run([str(tool), "-i", str(source)], capture_output=True, text=True, encoding="utf-8")
        if "enum members open and Open have the same Go name EOpen" not in r.stderr:
            problems.append(f"open and Open: {r.stderr or 'accepted'}")
    return problems


def main():
    lang = sys.argv[1]
    tool, source = (pathlib.Path(p).resolve() for p in sys.argv[2:4])
    if lang == "ts":
        problems = check_ts(tool, source, False) + ["bigint: " + p for p in check_ts(tool, source, True)]
    elif lang == "go":
        problems = [f"{mode}: {p}" for mode in GO_HOLD for p in check_go(tool, source, mode)] + check_go_modes(tool)
    else:
        sys.exit(f"unknown language {lang}")
    for p in problems:
        print(p)
    print(f"{lang}: {len(TS_VALUES)} values, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
