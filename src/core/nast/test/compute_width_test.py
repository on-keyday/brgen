#!/usr/bin/env python3
"""u4 や u12 の式は、型の幅で切らずに計算すること (`u8(x * 4)` は x :u4 が 5 なら 20)。

    python compute_width_test.py go <nast2go> <compute_width.bgn>
    python compute_width_test.py ts <nast2ts> <compute_width.bgn>

どの format も、式の値を入力の値と比べる。正しい値は読めて、型の幅で切った値は断る。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

# 幅: (a, b)。8 / 16 / 32 / 64 ビットには収まる
WIDTHS = {4: (15, 14), 7: (100, 101), 12: (4095, 4000), 24: (16777215, 16000000), 40: (1099511627775, 1000000000000)}


def values(width, a, b):
    yield a + b
    yield a * (2 if width == 7 else 4)
    yield a << (1 if width == 7 else 2)
    yield (a + b) // 2
    yield (a + b) >> 1
    yield a + b - 1 if width == 7 else (a + b) * 2 - b
    yield a + b


def cases():
    """(format, 入力, 読めるか)"""
    for width, (a, b) in WIDTHS.items():
        head = ((a << width | b) << (2 if width == 7 else 0)).to_bytes((2 * width + 7) // 8, "big")
        right = list(values(width, a, b))
        for cut in range(-1, len(right)):  # -1 は全て正しい値、他は 1 つだけを型の幅で切る
            put = [v % (1 << width) if i == cut else v for i, v in enumerate(right)]
            if cut == -1 or put != right:
                yield f"Narrow{width}", (head + b"".join(v.to_bytes(8, "big") for v in put)).hex(), cut == -1


TS_MAIN = """import * as mod from './gen.ts';
import { readFileSync } from 'node:fs';
const out = JSON.parse(readFileSync(0, 'utf8')).map(([name, data]: [string, string]) => {
    const m = mod as any;
    try {
        const v = m[`decode${name}Exact`](Buffer.from(data, 'hex'));
        return Buffer.from(m[`encode${name}`](v)).toString('hex') === data ? 'ok' : 'encode gives other bytes';
    } catch (e) { return String(e); }
});
console.log(JSON.stringify(out));
"""

GO_MAIN = """package main

import (
	"encoding/hex"
	"encoding/json"
	"os"
)

type codec interface {
	Decode(buf []byte) ([]byte, error)
	Append(out []byte) ([]byte, error)
}

func one(v codec, data string) string {
	b, _ := hex.DecodeString(data)
	if _, err := v.Decode(b); err != nil {
		return err.Error()
	}
	enc, err := v.Append(nil)
	if err != nil {
		return err.Error()
	}
	if hex.EncodeToString(enc) != data {
		return "encode gives other bytes"
	}
	return "ok"
}

func main() {
	json.NewEncoder(os.Stdout).Encode([]string{
@CASES@
	})
}
"""


def check(lang, tool, source, options=()):
    all_cases = list(cases())
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / f"gen.{lang}"), *options], capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            return ["a format was not generated:\n" + r.stderr]
        if lang == "ts":
            (d / "main.ts").write_text(TS_MAIN, encoding="utf-8")
            command = ["node", "main.ts"]
        else:
            lines = "\n".join(f'\t\tone(&{name}{{}}, "{data}"),' for name, data, _ in all_cases)
            (d / "main.go").write_text(GO_MAIN.replace("@CASES@", lines), encoding="utf-8")
            (d / "go.mod").write_text("module width\n\ngo 1.21\n", encoding="utf-8")
            command = ["go", "run", "."]
        r = subprocess.run(command, cwd=d, input=json.dumps(all_cases), capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            return [r.stderr]
    return [f"{' '.join(options)} {name} {data}: {got}, want {'ok' if good else 'an error of a check'}"
            for (name, data, good), got in zip(all_cases, json.loads(r.stdout), strict=True)
            if (got == "ok") != good or (not good and "assertion failed" not in got)]


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    problems = check(lang, tool, source)
    if lang == "ts":
        problems += check(lang, tool, source, ("--use-bigint",))
    if problems:
        sys.exit("\n".join(problems))


main()
