#!/usr/bin/env python3
"""`x :T(input = data)` の encode が、data とその長さを x から作り直すこと (lowering/from_bytes)。

    python from_bytes_test.py go <nast2go> <from_bytes.bgn>
    python from_bytes_test.py ts <nast2ts> <from_bytes.bgn>

decode した値の field を書き換えてから encode し、出た byte 列と、その後の値を見る。
大きさを数える口は、値を変えずに encode と同じ長さ (か失敗) を返す。長さに入らない時の失敗は、値を元のまま残す。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

DEPTH = 60


def deep():
    out = b"\0"
    for _ in range(DEPTH):
        out = b"\1" + len(out).to_bytes(2, "big") + out
    return out.hex()


B = bytes.fromhex
# (format, decode する入力, 入れる値, encode の結果か None, 後の値)。str は byte 列の hex
CASES = [
    ("P", "03aabbcc07", {"n": 5, "data": "0909", "x.r": "010203"}, "0301020307", {"n": 3, "data": "010203"}),
    ("P", "0007", {"x.r": ""}, "0007", {"n": 0}),
    ("P", "02aabb00", {"x.r": "01" * 300}, None, {"n": 2, "data": "aabb"}),
    ("P", "02aabb00", {"x.r": "01" * 255}, "ff" + "01" * 255 + "00", {"n": 255}),
    ("Fixed", "0000", {"x": 0x1234}, "1234", {"data": "1234"}),
    ("Expr", "01aabb", {"data": "09", "x.r": "1234"}, "011234", {"n": 1, "data": "1234"}),
    ("Expr", "01aabb", {"x.r": "123456"}, None, {"n": 1, "data": "aabb"}),
    ("Member", "01aa", {"data": "", "x.r": "12"}, "0112", {"h.n": 1, "data": "12"}),
    ("Member", "01aa", {"x.r": "1234"}, None, {"h.n": 1, "data": "aa"}),
    ("Variable", "ff00" + "aa" * 255, {"x.r": "01" * 255}, "ff00" + "01" * 255, {"l.a": 255}),
    ("Variable", "01aa", {"x.r": "1234"}, None, {"l.a": 1, "data": "aa"}),
    ("Nested", "050301020307", {"m": 9, "outer": "", "x.n": 0, "x.data": "", "x.x.r": "0405"}, "0402040507", {"m": 4, "outer": "02040507", "x.n": 2}),
    ("Window", "050301020307", {"w.n": 0, "w.data": "", "w.x.r": "040506"}, "050304050607", {"w.n": 3}),
    ("Window", "050301020307", {"w.x.r": "04"}, None, {"len": 5}),
    ("Shared", "a1ff07", {"n": 7, "x.r": "010203"}, "a301020307", {"n": 3, "a": 10}),
    ("Shared", "a1ff07", {"x.r": "01" * 16}, None, {"n": 1, "data": "ff"}),
    ("Used", "0001aabb0102", {"n": 9, "data": "", "x.r": "01020304", "more": "05060708"}, "000401020304050607080102", {"n": 4}),
    ("Used", "0001aabb0102", {"x.r": "0102030405", "more": "0102030405"}, None, {}),
    ("Used", "0001aabb0102", {"n": 2, "x.r": "03"}, "000103bb0102", {"n": 1}),
    ("Signed", "01aa", {"x.r": "02" * 127}, "7f" + "02" * 127, {"n": 127}),
    ("Signed", "01aa", {"x.r": "02" * 128}, None, {"n": 1}),
    ("Long", "0000000000000001aa", {"x.r": "0203"}, "00000000000000020203", {"data": "0203"}),
    ("Holder", "0201aa0502bbcc06", {"items[0].x.r": "010203", "items[1].n": 0}, "02030102030502bbcc06", {"items[0].n": 3, "items[1].n": 2}),
    ("Tail", "aabb0102", {"data": "", "x.r": "030405"}, "0304050102", {"data": "030405"}),
    ("Arm", "0102aabb", {}, "0102aabb", {}),
    ("Arm", "0207", {}, "0207", {}),
    ("Deep", deep(), {}, deep(), {}),
]
# 作り直した後の検査で失敗する物。data と長さは変わった後 (ADR 0070)
LATE = [("Window", {"w.x.r": "04"}), ("Used", {"x.r": "0102030405", "more": "0102030405"})]
# decode が断る入力: 余る、足りない
REJECTED = [("Fixed", "00"), ("FixedBad", "010203"), ("Nested", "06030102030708"), ("Nested", "0403010203"), ("Arm", "0101aa"), ("Arm", "0103aabbcc")]


TS_MAIN = """import * as mod from './gen.ts';
import { readFileSync } from 'node:fs';
const m = mod as any;
const hex = (b: Uint8Array) => Buffer.from(b).toString('hex');
const show = (x: unknown) => JSON.stringify(x, (_, v) => v instanceof Uint8Array ? hex(v) : typeof v === 'bigint' ? String(v) : v);
const attempt = (f: () => unknown) => { try { return f(); } catch { return null; } };
const [cases, rejected] = JSON.parse(readFileSync(0, 'utf8'));
const out: unknown[] = [];
for (const [name, data, values, , after] of cases) {
    const v = m[`decode${name}Exact`](new Uint8Array(Buffer.from(data, 'hex')));
    for (const [path, x] of Object.entries(values)) {
        new Function('v', 'x', `v.${path} = typeof v.${path} === 'bigint' ? BigInt(x) : x`)(v, typeof x === 'string' ? new Uint8Array(Buffer.from(x, 'hex')) : x);
    }
    const before = show(v);
    const size = attempt(() => m[`encodedSize${name}`](v));
    const kept = show(v) === before;
    const into = attempt(() => { const b = new Uint8Array(70000); return hex(b.subarray(0, m[`encode${name}Into`](v, b, 0))); });
    const failed_kept = into !== null || show(v) === before;
    const bytes = attempt(() => hex(m[`encode${name}`](v)));
    const now = Object.keys(after).map((p) => { const x = new Function('v', `return v.${p}`)(v); return x instanceof Uint8Array ? hex(x) : Number(x); });
    out.push([bytes, into, size, kept, failed_kept, now]);
}
out.push(rejected.map(([name, data]: string[]) => attempt(() => m[`decode${name}Exact`](new Uint8Array(Buffer.from(data, 'hex')))) === null));
console.log(JSON.stringify(out));
"""

GO_MAIN = """package main

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"strings"
)

func unhex(s string) []byte {
	b, err := hex.DecodeString(s)
	if err != nil {
		panic(err)
	}
	return b
}

func show(v any) string {
	b, err := json.Marshal(v)
	if err != nil {
		panic(err)
	}
	// 空の slice は、読む口によって nil か長さ 0
	return strings.ReplaceAll(string(b), "null", `""`)
}

func text(b []byte, err error) any {
	if err != nil {
		return nil
	}
	return hex.EncodeToString(b)
}

func run(v any, size func() (int, error), enc func([]byte) ([]byte, error), now func() []any) []any {
	before := show(v)
	n, err := size()
	var counted any = n
	if err != nil {
		counted = nil
	}
	kept := show(v) == before
	first := text(enc(nil))
	failedKept := first != nil || show(v) == before
	return []any{text(enc(nil)), first, counted, kept, failedKept, now()}
}

func main() {
	out := []any{}
	%s
	rejected := []bool{}
	%s
	out = append(out, rejected)
	if err := json.NewEncoder(os.Stdout).Encode(out); err != nil {
		panic(err)
	}
	_ = fmt.Sprint
}
"""


def go_path(path):
    return "v." + ".".join(p[0].upper() + p[1:] for p in path.split("."))


def go_main(cases):
    runs = []
    for name, data, values, _, after in cases:
        sets = "; ".join(f'{go_path(p)} = ' + (f'unhex("{x}")' if isinstance(x, str) else str(x)) for p, x in values.items())
        now = ", ".join(f"hex.EncodeToString({go_path(p)}[:])" if isinstance(x, str) else go_path(p) for p, x in after.items())
        runs.append(f"""{{
		v := &{name}{{}}
		if rest, err := v.Decode(unhex("{data}")); err != nil || len(rest) != 0 {{
			panic(fmt.Sprint("{name} {data[:40]}: ", err, rest))
		}}
		w := &{name}{{}}
		if err := w.Read(bytes.NewReader(unhex("{data}"))); err != nil || show(v) != show(w) {{
			panic(fmt.Sprint("{name}: Read gives another value than Decode: ", err))
		}}
		{sets}
		out = append(out, run(v, v.EncodedSize, v.Append, func() []any {{ return []any{{{now}}} }}))
	}}""")
    rejects = [f"""{{
		v, w := &{name}{{}}, &{name}{{}}
		_, err := v.Decode(unhex("{data}"))
		rejected = append(rejected, err != nil && w.Read(bytes.NewReader(unhex("{data}"))) != nil)
	}}""" for name, data in REJECTED]
    return GO_MAIN % ("\n\t".join(runs), "\n\t".join(rejects))


def check(lang, tool, source, flags):
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        cases = CASES
        if "--union=noheap" in flags:  # 自分を値で持つ Deep は Go の型にならない
            text = source.read_text(encoding="utf-8")
            source = d / source.name
            source.write_text(text[:text.index("format Deep:")], encoding="utf-8")
            cases = [c for c in CASES if c[0] != "Deep"]
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / f"gen.{lang}"), *flags], capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            return ["a format was not generated:\n" + r.stderr]
        if lang == "go":
            (d / "go.mod").write_text("module m\n\ngo 1.21\n", encoding="utf-8")
            (d / "main.go").write_text(go_main(cases), encoding="utf-8")
            r = subprocess.run(["go", "run", "."], cwd=d, capture_output=True, text=True, encoding="utf-8", timeout=100)
        else:
            (d / "main.ts").write_text(TS_MAIN, encoding="utf-8")
            r = subprocess.run(["node", str(d / "main.ts")], input=json.dumps([cases, REJECTED]), capture_output=True, text=True, encoding="utf-8", timeout=60)
        if r.returncode:
            return [r.stderr[:3000]]
    *got, rejected = json.loads(r.stdout)
    problems = []
    for (name, data, values, want, after), (encoded, first, size, kept, failed_kept, now) in zip(cases, got, strict=True):
        label = f"{name} {str(values)[:60]}"
        if encoded != want or first != want:
            problems.append(f"{label}: encode gives {str(first)[:80]}, then {str(encoded)[:80]}, want {str(want)[:80]}")
        if size != (None if want is None else len(want) // 2):
            problems.append(f"{label}: the size is {size}")
        if not kept:
            problems.append(f"{label}: counting the size changes the value")
        if not failed_kept and (name, values) not in LATE:
            problems.append(f"{label}: a failed encode changes the value")
        if now != list(after.values()):
            problems.append(f"{label}: after the encode {now}, want {list(after.values())}")
    problems += [f"{name} {data} was read" for (name, data), ok in zip(REJECTED, rejected, strict=True) if not ok]
    return problems


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    modes = [[], ["--union=noheap"]] if lang == "go" else [[], ["--use-bigint"]]
    problems = []
    for flags in modes:
        problems += [f"{' '.join(flags)} {p}" for p in check(lang, tool, source, flags)]
    print("\n".join(problems))
    print(f"{lang}: {len(CASES)} values, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
