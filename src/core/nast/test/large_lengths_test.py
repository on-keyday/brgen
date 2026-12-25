#!/usr/bin/env python3
"""4 GiB を超える固定長が、生成した code に切られずに出ること。

使い方: large_lengths_test.py <nast2go か nast2ts> <large_lengths.bgn>

size_t が 32 bit の生成器 (wasm32) で、個数や bit 数が桁落ちすると、短い長さの code が黙って出る。
"""
import re
import subprocess
import sys


def main():
    r = subprocess.run([sys.argv[1], sys.argv[2]], capture_output=True, timeout=60)
    text = (r.stdout + r.stderr).decode("utf-8", errors="replace")
    problems = [] if r.returncode == 0 else [f"exit code {r.returncode}: {text}"]
    # 4294967297 個の u8 と、後ろの固定長 (536870913 byte は 2^32 bit を超える)
    for number in ("4294967297", "536870913"):
        if not re.search(rf"\b{number}\b", r.stdout.decode("utf-8", errors="replace")):
            problems.append(f"{number} is not in the output")
    if not re.search(r"(r\.end - r\.off|len\(buf\) - \*off) - 536870913\b", text):
        problems.append("the bytes kept for the field after `[..]` are not 536870913")
    if not re.search(r"skipped Bits: .*bit array has more elements", text):
        problems.append("the bit array of 4294967304 elements was not refused")
    if problems:
        sys.exit("\n".join(problems))


main()
