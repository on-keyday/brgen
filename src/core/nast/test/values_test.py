#!/usr/bin/env python3
"""読んだ値、書き戻した byte 列、長さを、手で書いた期待値と比べる。

    python values_test.py go <nast2go> <testdata/values>
    python values_test.py ts <nast2ts> <testdata/values>

testdata/values の <名前>.bgn と <名前>.json の組を全部見る。json は
[format, 入力 (hex), 期待する値] の列で、値が null なら読めないのが正しい。入力が null の行は、
その format を生成しないのが正しいことを表し、3 つ目は理由に含まれる文。
4 つ目がある行は、書き戻せないのが正しい。その数は、読んだ後に残る byte 数。
byte 列は hex で、数でない浮動小数は "nan" / "inf" / "-inf" と書く。腕の中の field は、腕の外の field と並べて書く。
field の名前は大文字小文字と _ を無視して比べる。
Go は slice の口と reader の口 (1 byte ずつしか返さない reader) の両方で読む。どちらの言語も、
前に別の byte がある buffer の途中からも読む (位置は decode を呼んだ所から数える)。
"""
import json
import pathlib
import re
import subprocess
import sys
import tempfile

TS_MAIN = """import { readFileSync } from 'node:fs';
const out = [];
for (const [module, name, data, , left] of JSON.parse(readFileSync(0, 'utf8')))
for (const before of [0, 3]) {
    const m = await import(`./${module}.ts`);
    let v;
    try {
        const buf = new Uint8Array(Buffer.from('ee'.repeat(before) + data, 'hex'));
        if (left === undefined && before === 0) {
            v = m[`decode${name}Exact`](buf);
        } else {
            const r = m[`decode${name}`](buf, before);
            if (buf.length - r.offset !== (left ?? 0)) {
                out.push([null, '', 0]);
                continue;
            }
            v = r.value;
        }
    } catch (e) {
        if (!(e instanceof m.DecodeError || (left !== undefined && e instanceof RangeError && /--use-bigint/.test(e.message)))) {
            throw e;
        }
        out.push([null, '', 0]);
        continue;
    }
    const plain = (x: any): any => {
        if (x instanceof Uint8Array) { return Buffer.from(x).toString('hex'); }
        if (typeof x === 'number' && !Number.isFinite(x)) { return Number.isNaN(x) ? 'nan' : x > 0 ? 'inf' : '-inf'; }
        if (typeof x === 'bigint') { return `n${x}`; }
        if (Array.isArray(x)) { return x.map(plain); }
        if (x !== null && typeof x === 'object') { return Object.fromEntries(Object.entries(x).map(([k, y]) => [k, plain(y)])); }
        return x;
    };
    if (left !== undefined) {
        for (const f of ['encode', 'encodedSize']) {
            try {
                m[f + name](v);
            } catch (e) {
                if (e instanceof m.EncodeError) { continue; }
                throw e;
            }
            throw new Error(`${f}${name} did not fail`);
        }
        out.push([plain(v), '', 0]);
        continue;
    }
    out.push([plain(v), Buffer.from(m[`encode${name}`](v)).toString('hex'), m[`encodedSize${name}`](v)]);
}
console.log(JSON.stringify(out));
"""

GO_MAIN = """package main

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"math"
	"os"
	"reflect"
	"strings"
	"testing/iotest"
@IMPORTS@
)

type value interface {
	DecodeSlice([]byte, *int) error
	Read(io.Reader) error
	Append([]byte) ([]byte, error)
	EncodedSize() (int, error)
}

func plain(v reflect.Value) any {
	switch v.Kind() {
	case reflect.Pointer, reflect.Interface:
		if v.IsNil() {
			return nil
		}
		return plain(v.Elem())
	case reflect.Struct:
		m := map[string]any{}
		for i := 0; i < v.NumField(); i++ {
			if v.Type().Field(i).IsExported() {
				m[v.Type().Field(i).Name] = plain(v.Field(i))
			}
		}
		return m
	case reflect.Slice, reflect.Array:
		if v.Type().Elem().Kind() == reflect.Uint8 {
			b := make([]byte, v.Len())
			for i := range b {
				b[i] = byte(v.Index(i).Uint())
			}
			return hex.EncodeToString(b)
		}
		l := []any{}
		for i := 0; i < v.Len(); i++ {
			l = append(l, plain(v.Index(i)))
		}
		return l
	case reflect.Float32, reflect.Float64:
		if x := v.Float(); math.IsNaN(x) {
			return "nan"
		} else if math.IsInf(x, 0) {
			return strings.TrimPrefix(strings.ToLower(fmt.Sprint(x)), "+")
		} else {
			return x // the digits of a float64: those of a float32 are fewer
		}
	}
	return v.Interface()
}

func must(err error) {
	if err != nil {
		panic(err)
	}
}

func main() {
	makers := map[string]func() value{
@MAKERS@
	}
	var cases [][]any
	must(json.NewDecoder(os.Stdin).Decode(&cases))
	out := [][]any{}
	for _, c := range cases {
		b, _ := hex.DecodeString(c[2].(string))
		left := 0
		if len(c) == 5 {
			left = int(c[4].(float64))
		}
		for _, way := range []string{"slice", "middle", "stream"} {
			x := makers[c[0].(string)+"."+c[1].(string)]()
			rest := []byte{}
			var err error
			if way == "stream" {
				r := bytes.NewReader(b)
				err = x.Read(iotest.OneByteReader(r))
				if err == nil {
					rest, err = io.ReadAll(r)
				}
				if len(c) == 5 && len(rest) <= left {
					left = len(rest) // it may have read ahead
				}
			} else {
				off := 0
				if way == "middle" {
					off = 3
				}
				data := append([]byte("\xee\xee\xee")[:off:off], b...)
				err = x.DecodeSlice(data, &off)
				if err == nil {
					rest = data[off:]
				}
			}
			if err != nil || len(rest) != left {
				out = append(out, []any{nil, "", 0})
				continue
			}
			enc, err := x.Append(nil)
			size, err2 := x.EncodedSize()
			if len(c) == 5 {
				if err == nil || err2 == nil {
					panic(fmt.Sprint(c, " was encoded"))
				}
				out = append(out, []any{plain(reflect.ValueOf(x)), "", 0})
				continue
			}
			must(err)
			must(err2)
			out = append(out, []any{plain(reflect.ValueOf(x)), hex.EncodeToString(enc), size})
		}
	}
	must(json.NewEncoder(os.Stdout).Encode(out))
}
"""


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", **kw)
    if r.returncode:
        sys.exit(r.stderr)
    return r


def normal(v):
    if isinstance(v, dict):
        # 腕の中の field は、Go では Variant (if が並ぶと Variant_X も) の中、TS では $ で
        # 始まる目印と並んで来る
        arms = [k for k in v if k == "Variant" or k.startswith("Variant_")]
        flat = {k: x for k, x in v.items() if not k.startswith("$") and k not in arms}
        out = {k.replace("_", "").lower(): normal(x) for k, x in flat.items()}
        for k in arms:
            out |= normal(v[k] or {})  # 腕の中の分岐も同じ形で入っている
        return out
    if isinstance(v, list):
        return [normal(x) for x in v]
    if isinstance(v, str) and re.fullmatch(r"n-?\d+", v):
        return int(v[1:])
    return v


def same(got, want):
    if isinstance(want, dict) and isinstance(got, dict):
        return got.keys() == want.keys() and all(same(got[k], want[k]) for k in want)
    if isinstance(want, list) and isinstance(got, str) and all(isinstance(x, int) for x in want):
        return got == bytes(x & 0xff for x in want).hex()  # Go の []uint8 は、8 bit に満たない要素でも byte 列で来る
    if isinstance(want, list) and isinstance(got, list):
        return len(got) == len(want) and all(map(same, got, want))
    if isinstance(want, float) and isinstance(got, (int, float)):
        return float(got) == want  # 大きい数は、少ない桁の整数として書かれてくる
    return got == want


def check(lang, tool, sources, options):
    cases = [(s.stem, *c) for s in sources for c in json.loads(s.with_suffix(".json").read_text(encoding="utf-8"))]
    refused = {(m, f): why for m, f, data, why, *_ in cases if data is None}
    cases = [c for c in cases if c[2] is not None]
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        for s in sources:
            target = d / f"{s.stem}.ts" if lang == "ts" else d / s.stem / "gen.go"
            target.parent.mkdir(exist_ok=True)
            r = run([str(tool), "-i", str(s), "-o", str(target), *options])
            skipped = dict(re.findall(r"(?m)^nast2\w+: skipped ([^:]+): (.*)", r.stderr))
            want = {f: why for (m, f), why in refused.items() if m == s.stem}
            if skipped.keys() != want.keys() or any(want[f] not in why for f, why in skipped.items()):
                sys.exit(f"{s.name}: expected to refuse {want}, but:\n{r.stderr}")
            if lang == "go":
                target.write_text(re.sub(r"(?m)^package \w+", f"package {s.stem}", target.read_text(encoding="utf-8"), count=1), encoding="utf-8")
        if lang == "go":
            makers = sorted({(m, f) for m, f, *_ in cases})
            main = GO_MAIN.replace("@IMPORTS@", "\n".join(f'\t"values/{s.stem}"' for s in sources if any(m == s.stem for m, _ in makers)))
            main = main.replace("@MAKERS@", "\n".join(f'\t\t"{m}.{f}": func() value {{ return &{m}.{f}{{}} }},' for m, f in makers))
            (d / "main.go").write_text(main, encoding="utf-8")
            (d / "go.mod").write_text("module values\n\ngo 1.21\n", encoding="utf-8")
            cmd, each = ["go", "run", "."], 3
        else:
            (d / "main.ts").write_text(TS_MAIN, encoding="utf-8")
            (d / "package.json").write_text('{"type": "module"}', encoding="utf-8")
            cmd, each = ["node", str(d / "main.ts")], 2
        out = json.loads(run(cmd, cwd=d, input=json.dumps(cases)).stdout)
    problems = []
    for (module, name, data, want, *left), got in zip([c for c in cases for _ in range(each)], out, strict=True):
        expected = [normal(want), *(["", 0] if left else [data, len(data) // 2])] if want is not None else [None, "", 0]
        if not same([normal(got[0]), *got[1:]], expected):
            problems.append(f"{module} {name} {data} {options}:\n  got  {got}\n  want {expected}")
    return problems


def main():
    lang, tool, sources = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), sorted(pathlib.Path(sys.argv[3]).resolve().glob("*.bgn"))
    problems = []
    for options in ([[]] if lang == "go" else [[], ["--use-bigint"]]):
        problems += check(lang, tool, sources, options)
    if problems:
        sys.exit("\n".join(problems))


main()
