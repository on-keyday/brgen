#!/usr/bin/env python3
"""field の幅に入る端の値は encode して元に戻り、入らない値は encode が断ること。

    python width_test.py go <nast2go> <width.bgn>
    python width_test.py ts <nast2ts> <width.bgn>

書く側は mask と shift で値を切るので、確かめないと入らない値が黙って別の値になる。
Go の uint8 などは型がそのまま幅なので、断るのは型より狭い field だけ。TS はどの整数も。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

# (format, 正しい入力, 値の場所, 幅)。場所は .bgn の名前で、[i] は要素
FIELDS = [
    ("Group", "00" * 8, "a", "u3"),
    ("Group", "00" * 8, "b", "u13"),
    ("Group", "00" * 8, "k", "u4"),
    ("Group", "00" * 8, "c[2]", "u4"),
    ("Group", "00" * 8, "d", "i12"),
    ("Group", "00" * 8, "e", "u20"),
    ("Bytes", "00" * 6 + "01" + "00" * 15, "a", "u24"),
    ("Bytes", "00" * 6 + "01" + "00" * 15, "b", "i24"),
    ("Bytes", "00" * 6 + "01" + "00" * 15, "list[0]", "u24"),
    ("Bytes", "00" * 6 + "01" + "00" * 15, "nested[1][1]", "u24"),
    ("Routed", "80", "a", "u7"),
    ("Routed", "0000", "b", "u15"),
    ("Native", "00" * 28, "a", "u8"),
    ("Native", "00" * 28, "b", "i8"),
    ("Native", "00" * 28, "c", "u16"),
    ("Native", "00" * 28, "d", "i32"),
    ("Native", "00" * 28, "e", "u64"),
    ("Native", "00" * 28, "f", "i64"),
    ("Native", "00" * 28, "list[1]", "u16"),
    ("Put", "00" * 3, "a", "u8"),
    ("Put", "00" * 3, "b", "i8"),
    ("Put", "00" * 3, "c", "u4"),
] + [
    (f"Word{order}", "00" * 4, path, width)
    for order in ("LL", "LM", "BL", "BM", "RL", "RM") for path, width in (("k", "u24"), ("l", "i7"), ("m", "u1"))
] + [
    ("WordU", "00" * 8, "v", "u64"),
    ("WordI", "00" * 8, "v", "i64"),
    ("Packed", "0000", "inner.p", "u3"),
    ("Packed", "0000", "inner.k", "u2"),
    ("Packed", "0000", "inner.q", "i3"),
]

# (場所, 幅, 入れる値, 読み直した値)。None は断るのが正しい
FLOATS = [
    ("a", "f16", "65504", "65504"), ("a", "f16", "65519.5", "65504"), ("a", "f16", "65520", None), ("a", "f16", "-65520", None),
    ("a", "f16", "1e30", None), ("a", "f16", "Infinity", "Infinity"), ("a", "f16", "-Infinity", "-Infinity"), ("a", "f16", "NaN", "NaN"),
    ("a", "f16", "2049", "2048"), ("a", "f16", "2051", "2052"), ("a", "f16", "2050", "2050"),
    # 2^-24 が最小の非正規化数。半分は偶数の 0 へ、それより大きければ上へ。最大の非正規化数の上は 2^-14
    ("a", "f16", "5.960464477539063e-8", "5.960464477539063e-8"), ("a", "f16", "2.9802322387695312e-8", "0"), ("a", "f16", "2.9802325940409414e-8", "5.960464477539063e-8"),
    ("a", "f16", "8.940696716308594e-8", "1.1920928955078125e-7"), ("a", "f16", "6.103515625e-5", "0.00006103515625"), ("a", "f16", "6.1005353927612305e-5", "0.00006103515625"),
    ("list[1]", "f16", "1.5", "1.5"), ("list[1]", "f16", "65520", None),
    ("b", "f32", "0.5", "0.5"), ("b", "f32", "3.4028234663852886e38", "3.4028234663852886e+38"), ("b", "f32", "Infinity", "Infinity"),
    ("c", "f64", "1e300", "1e+300"),
]
# number は f64 なので f32 に入らない値も持てる。Go の float32 は持てない
TS_FLOATS = [("b", "f32", "3.4028235677973366e38", None), ("b", "f32", "-1e39", None), ("b", "f32", "3.402823567797336e38", "3.4028234663852886e+38"), ("b", "f32", "0.1", "0.10000000149011612")]
FLOAT_INPUT = ("Floats", "00" * 18)


def limits(width):
    bits = int(width[1:])
    return (-(1 << bits - 1), (1 << bits - 1) - 1) if width[0] == "i" else (0, (1 << bits) - 1)


TS_MAIN = """import * as mod from './gen.ts';
import { readFileSync } from 'node:fs';
const [big, cases] = JSON.parse(readFileSync(0, 'utf8'));
const message = (f: () => unknown) => { try { f(); return ''; } catch (e) { return `${(e as Error).name}: ${(e as Error).message}`; } };
const out = [];
for (const [name, data, path, text] of cases) {
    const m = mod as any;
    const v = m[`decode${name}Exact`](Buffer.from(data, 'hex'));
    const now = new Function('v', `return v.${path}`);
    const value = typeof now(v) === 'bigint' && /^-?\\d+$/.test(text) ? BigInt(text) : Number(text);
    new Function('v', 'x', `v.${path} = x`)(v, value);
    const errors = [message(() => m[`encode${name}`](v)), message(() => m[`encodedSize${name}`](v))];
    const back = errors[0] ? '' : String(now(m[`decode${name}Exact`](m[`encode${name}`](v))));
    out.push([errors, back, String(value)]);
}
console.log(JSON.stringify(out));
"""


def judge(problems, case, width, accept, errors, same):
    label = " ".join(map(str, case))
    if accept:
        if any(errors) or not same:
            problems.append(f"{label}: {errors}, comes back: {same}")
    else:
        want = f"does not fit in {width}"
        problems += [f"{label}: {what} says {e or 'nothing'!r}, want {want!r}" for what, e in zip(("encode", "encodedSize"), errors) if want not in e]


def check_ts(tool, source, big):
    cases = []
    for name, data, path, width in FIELDS:
        lo, hi = limits(width)
        # number は 2^53 を超えると隣の値と区別できないので、確実に外の値を使う
        exact = big or int(width[1:]) <= 32
        if exact:
            cases += [((name, data, path, str(x)), width, lo <= x <= hi) for x in (lo, hi, lo - 1, hi + 1)]
        else:
            cases += [((name, data, path, str(x)), width, ok) for x, ok in ((0, True), (2 * hi + 2, False), (lo - 4096, False))]
        if not (big and int(width[1:]) > 32):
            cases += [((name, data, path, x), width, False) for x in ("0.5", "NaN")]
    floats = FLOATS + TS_FLOATS
    cases += [((*FLOAT_INPUT, path, text), width, back is not None) for path, width, text, back in floats]
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / "gen.ts")] + (["--use-bigint"] if big else []), capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            return ["a format was not generated:\n" + r.stderr]
        (d / "main.ts").write_text(TS_MAIN, encoding="utf-8")
        r = subprocess.run(["node", str(d / "main.ts")], input=json.dumps([big, [c[0] for c in cases]]), capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            return [r.stderr]
    problems = []
    wants = [None] * (len(cases) - len(floats)) + [f[3] for f in floats]
    for (case, width, accept), (errors, back, value), want in zip(cases, json.loads(r.stdout), wants, strict=True):
        judge(problems, case, width, accept, errors, back == (want or value))
    return problems


GO_MAIN = """package main

import (
	"encoding/hex"
	"encoding/json"
	"math"
	"os"
)

type codec interface {
	Decode(buf []byte) ([]byte, error)
	Append(out []byte) ([]byte, error)
	EncodedSize() (int, error)
}

var out = [][]any{}

func message(err error) string {
	if err != nil {
		return err.Error()
	}
	return ""
}

func one[T codec](v, back T, data string, set func(T), same func(T) bool) {
	b, _ := hex.DecodeString(data)
	if _, err := v.Decode(b); err != nil {
		panic(err)
	}
	set(v)
	enc, err := v.Append(nil)
	_, size := v.EncodedSize()
	ok := false
	if err == nil {
		_, e := back.Decode(enc)
		ok = e == nil && same(back)
	}
	out = append(out, []any{[]string{message(err), message(size)}, ok})
}

func main() {
@CASES@
	json.NewEncoder(os.Stdout).Encode(out)
}
"""


def check_go(tool, source):
    cases, lines = [], []
    for name, data, path, width in FIELDS:
        lo, hi = limits(width)
        bits = int(width[1:])
        holds = next(b for b in (8, 16, 32, 64) if b >= bits)
        clo, chi = limits(width[0] + str(holds))
        field = ".".join(x[0].upper() + x[1:] for x in path.split("."))
        for x in (lo, hi, lo - 1, hi + 1):
            if not clo <= x <= chi:
                continue  # Go の型が持てない値
            cases.append(((name, data, path, x), width, lo <= x <= hi))
            if name == "Routed":  # 腕の struct に直に入れる。setter は入らない値を断って false を返す
                arm = "Routed_TEq1" if path == "a" else "Routed_Default"
                fits = str(lo <= x <= hi).lower()
                set_ = f'if v.Set{field}({x}) != {fits} {{ panic("Set{field}({x})") }}; v.Variant = &{arm}{{{field}: {x}}}'
                same = f"x, ok := v.{field}(); return ok && x == {x}"
            else:
                set_, same = f"v.{field} = {x}", f"return v.{field} == {x}"
            lines.append(f'\tone(&{name}{{}}, &{name}{{}}, "{data}", func(v *{name}) {{ {set_} }}, func(v *{name}) bool {{ {same} }})')
    def spell(text):
        return {"NaN": "math.NaN()", "Infinity": "math.Inf(1)", "-Infinity": "math.Inf(-1)"}.get(text, text)

    for path, width, text, back in FLOATS:
        cases.append(((*FLOAT_INPUT, path, text), width, back is not None))
        kind = "float64" if width == "f64" else "float32"
        field = path[0].upper() + path[1:]
        same = f"v.{field} != v.{field}" if back == "NaN" else f"v.{field} == {kind}({spell(back or '0')})"
        lines.append(f'\tone(&Floats{{}}, &Floats{{}}, "{FLOAT_INPUT[1]}", func(v *Floats) {{ v.{field} = {kind}({spell(text)}) }}, func(v *Floats) bool {{ return {same} }})')
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / "gen.go")], capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            return ["a format was not generated:\n" + r.stderr]
        (d / "main.go").write_text(GO_MAIN.replace("@CASES@", "\n".join(lines)), encoding="utf-8")
        (d / "go.mod").write_text("module width\n\ngo 1.21\n", encoding="utf-8")
        r = subprocess.run(["go", "run", "."], cwd=d, capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            return [r.stderr]
    problems = []
    for (case, width, accept), (errors, same) in zip(cases, json.loads(r.stdout), strict=True):
        judge(problems, case, width, accept, errors, same)
    return problems


def check_put_constants(tool):
    """output.put(定数) は、1 byte に入らなければ生成の時に断る。"""
    problems = []
    for value, fits in (("0", True), ("255", True), ("256", False), ("-1", False), ("u8(300)", True)):
        text = f"format V:\n    x :u8\n    fn decode():\n        x = input.get(u8)\n    fn encode():\n        output.put({value})\n"
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "put.bgn"
            path.write_text(text, encoding="utf-8")
            r = subprocess.run([str(tool), str(path)], capture_output=True, text=True, encoding="utf-8")
        refused = f"{value} does not fit in the byte output.put writes" in r.stderr
        if refused == fits or ("skipped " in r.stderr) == fits:
            problems.append(f"output.put({value}): {r.stderr.strip() or 'generated'}")
    return problems


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    if lang == "go":
        problems = check_go(tool, source)
    else:
        problems = check_ts(tool, source, False) + ["bigint: " + p for p in check_ts(tool, source, True)]
    problems += check_put_constants(tool)
    if problems:
        sys.exit("\n".join(problems))


main()
