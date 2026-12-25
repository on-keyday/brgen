#!/usr/bin/env python3
"""実行時に決まるバイト順で読んだ値を、参照実装 (struct) と比べる。

    python endian_values_test.py go <nast2go> <endian_values.bgn>
    python endian_values_test.py ts <nast2ts> <endian_values.bgn>

unictest は往復を見るので、読む側と書く側で同じだけ順を誤ると通ってしまう。ここは読んだ値、
書き戻した byte 列、数えるだけの口の長さを見る。
"""
import json
import pathlib
import subprocess
import sys
import tempfile


def num(value, size, little, signed=False):
    return value.to_bytes(size, "little" if little else "big", signed=signed)


def cases():
    import struct
    out = []
    for flag in (0, 1, 7):
        little = flag != 0
        o = "<" if little else ">"
        v = {"little": flag, "before": 0x0102, "byte": 0x99, "a": 0x1122, "b": -0x01020304, "c": 0x01020304050607,
             "d": 0x010203, "e": -0x010203, "f": 1.5, "g": -2.25, "k": 0x1234, "list": [1, 0x0203, 0xFF00], "n": 2, "rest": [-2, 0x01020304]}
        data = bytes([flag]) + num(v["before"], 2, False) + bytes([v["byte"]]) + num(v["a"], 2, little) + num(v["b"], 4, little, True)
        data += num(v["c"], 8, little) + num(v["d"], 3, little) + num(v["e"], 3, little, True) + struct.pack(o + "f", v["f"]) + struct.pack(o + "d", v["g"])
        data += num(v["k"], 2, little) + b"".join(num(x, 2, little) for x in v["list"]) + bytes([v["n"]]) + b"".join(num(x, 4, little, True) for x in v["rest"])
        out.append(("ByCond", data, v))
        out.append(("ByBool", bytes([flag]) + num(0x01020304, 4, little), {"little": flag, "a": 0x01020304}))
        out.append(("Inverted", bytes([flag]) + num(-300, 2, little, True), {"little": flag, "a": -300}))
        # 腕の中の指定は、その腕の中だけに効く
        arm = num(0x0102, 2, True) if little else num(0x01020304, 4, False)
        out.append(("ByArm", bytes([flag]) + arm + num(0x0506, 2, False), {"little": flag, ("a" if little else "b"): 0x0102 if little else 0x01020304, "c": 0x0506}))
    return out


TS_MAIN = """import * as mod from './gen.ts';
import { readFileSync } from 'node:fs';
const out = [];
for (const [name, data] of JSON.parse(readFileSync(0, 'utf8'))) {
    const m = mod as any;
    const v = m[`decode${name}Exact`](Buffer.from(data, 'hex'));
    const plain = JSON.parse(JSON.stringify(v, (_, x) => typeof x === 'bigint' ? `n${x}` : x));
    out.push([plain, Buffer.from(m[`encode${name}`](v)).toString('hex'), m[`encodedSize${name}`](v)]);
}
console.log(JSON.stringify(out));
"""

GO_MAIN = """package main

import (
	"encoding/hex"
	"encoding/json"
	"os"
)

func main() {
	var cases [][2]string
	if err := json.NewDecoder(os.Stdin).Decode(&cases); err != nil {
		panic(err)
	}
	out := [][]any{}
	for _, c := range cases {
		b, _ := hex.DecodeString(c[1])
		v := make(map[string]any)
		var enc []byte
		var size int
		var err error
		switch c[0] {
@CASES@
		}
		if err != nil {
			panic(err)
		}
		out = append(out, []any{v, hex.EncodeToString(enc), size})
	}
	json.NewEncoder(os.Stdout).Encode(out)
}
"""


def go_case(name, fields):
    lines = [f'\t\tcase "{name}":', f"\t\t\tx := &{name}{{}}"]
    lines += [f"\t\t\tif _, err := x.Decode(b); err != nil {{ panic(err) }}", f"\t\t\tenc, err = x.Append(nil)",
              f"\t\t\tif err == nil {{ size, err = x.EncodedSize() }}"]
    for f in fields:
        camel = f[0].upper() + f[1:]
        if name == "ByArm" and f in "ab":
            lines.append(f'\t\t\tif y, ok := x.{camel}(); ok {{ v["{f}"] = y }}')
        else:
            lines.append(f'\t\t\tv["{f}"] = x.{camel}')
    return "\n".join(lines)


def check(lang, tool, source, options):
    all_cases = cases()
    fields = {}
    for name, _, v in all_cases:
        fields.setdefault(name, dict()).update(dict.fromkeys(v))
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / f"gen.{lang}"), *options], capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            sys.exit("a format was not generated:\n" + r.stderr)
        if lang == "go":
            (d / "main.go").write_text(GO_MAIN.replace("@CASES@", "\n".join(go_case(n, f) for n, f in fields.items())), encoding="utf-8")
            (d / "go.mod").write_text("module endian\n\ngo 1.21\n", encoding="utf-8")
            cmd = ["go", "run", "."]
        else:
            (d / "main.ts").write_text(TS_MAIN, encoding="utf-8")
            cmd = ["node", str(d / "main.ts")]
        r = subprocess.run(cmd, cwd=d, input=json.dumps([[n, x.hex()] for n, x, _ in all_cases]), capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            sys.exit(r.stderr)
    problems = []
    for (name, data, want), (got, enc, size) in zip(all_cases, json.loads(r.stdout), strict=True):
        got = {k: int(v[1:]) if isinstance(v, str) and v[:1] == "n" else v for k, v in got.items() if k in want}
        if got != want or enc != data.hex() or size != len(data):
            problems.append(f"{name} {data.hex()}:\n  got  {got} {enc} \n  want {want}")
    return problems


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    problems = []
    for options in ([[]] if lang == "go" else [[], ["--use-bigint"]]):
        problems += check(lang, tool, source, options)
    if problems:
        sys.exit("\n".join(problems))


main()
