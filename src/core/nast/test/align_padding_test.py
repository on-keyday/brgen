#!/usr/bin/env python3
"""input.align の field を encode するとき、短い分は 0 で埋め、長い分は捨てずに断ること。

    python align_padding_test.py <go|ts> <nast2go か nast2ts> <align_padding.bgn>
"""
import pathlib
import subprocess
import sys
import tempfile

# data の長さ、pad、書かれるはずの byte 列 (None は断る)
CASES = [
    ([1], [2, 3], "0101020307"),
    ([1], [2], "0101020007"),
    ([1], [], "0101000007"),
    ([1], [2, 3, 4], None),
    ([1, 1, 1], [], "0301010107"),
    ([1, 1, 1], [2], None),
]

GO = """package main

import (
	"encoding/hex"
	"fmt"
)

func main() {
	run := func(data, pad []uint8) {
		v := AlignPadding{N: uint8(len(data)), Data: data, Pad: pad, End: 7}
		_, sizeErr := v.EncodedSize()
		out, err := v.Append(nil)
		if (sizeErr != nil) != (err != nil) {
			fmt.Println("EncodedSize disagrees with Encode")
		} else if err != nil {
			fmt.Println("refused")
		} else {
			fmt.Println(hex.EncodeToString(out))
		}
	}
%s}
"""

TS = """import { encodeAlignPadding, encodedSizeAlignPadding } from './gen.ts';
const attempt = (f: () => string) => { try { return f(); } catch (e) { return /length of/.test(String(e)) ? 'refused' : String(e); } };
const run = (data: number[], pad: number[]) => {
    const v = { n: data.length, data: new Uint8Array(data), pad: new Uint8Array(pad), end: 7 };
    const size = attempt(() => String(encodedSizeAlignPadding(v)));
    const out = attempt(() => Buffer.from(encodeAlignPadding(v)).toString('hex'));
    console.log((size === 'refused') === (out === 'refused') ? out : 'encodedSize disagrees with encode');
};
%s"""


def main():
    lang = sys.argv[1]
    tool, source = (pathlib.Path(p).resolve() for p in sys.argv[2:4])
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        args = ["--package=main"] if lang == "go" else []
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / f"gen.{lang}"), *args], capture_output=True, text=True, encoding="utf-8")
        if r.returncode != 0 or "skipped " in r.stderr:
            sys.exit("a format was not generated:\n" + r.stderr)
        if lang == "go":
            calls = "".join("\trun([]uint8{%s}, []uint8{%s})\n" % tuple(", ".join(map(str, x)) for x in c[:2]) for c in CASES)
            (d / "main.go").write_text(GO % calls, encoding="utf-8")
            (d / "go.mod").write_text("module x\n\ngo 1.24\n", encoding="utf-8")
            command = ["go", "run", "."]
        else:
            (d / "main.ts").write_text(TS % "".join(f"run({c[0]}, {c[1]});\n" for c in CASES), encoding="utf-8")
            command = ["node", "main.ts"]
        r = subprocess.run(command, cwd=d, capture_output=True, text=True, encoding="utf-8")
        want = [c[2] or "refused" for c in CASES]
        if r.returncode != 0 or r.stdout.split("\n")[:-1] != want:
            sys.exit(f"want {want}\n{r.stdout}{r.stderr}")
        print(f"{len(CASES)} paddings written or refused as expected")


if __name__ == "__main__":
    main()
