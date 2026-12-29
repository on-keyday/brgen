#!/usr/bin/env python3
"""nast2kaitai が、.ksy に書けない形を場所つきの理由で断ることと、入口の format の選び方。

使い方: kaitai_refused_test.py <nast2kaitai> <testdata/kaitai/refused.bgn>

refused.bgn の format を 1 つずつ入口にする。`# ! 文言` はその行 (`# !v` は次の行) で断る文、`# = 文言` は .ksy に出る行。
"""
import re
import subprocess
import sys
import tempfile

ENDIAN = "input.endian = config.endian.big\n"
PART = ENDIAN + "format Part:\n    a :u8\nformat Whole:\n    p :Part\n"
# (名前, 入力, 引数, .ksy に出る文か、断る文)
ROOTS = [
    ("the last format", PART, [], True, "It reads format Whole (the last format of the file)."),
    ("--root", PART, ["--root", "Part"], True, "It reads format Part (chosen by --root)."),
    ("config.kaitai.root", 'config.kaitai.root("Part")\n' + PART, [], True, "It reads format Part (chosen by config.kaitai.root)."),
    ("--root goes first", 'config.kaitai.root("Part")\n' + PART, ["--root", "Whole"], True, "It reads format Whole (chosen by --root)."),
    ("formats left out", PART, ["--root", "Part"], True, "Formats that it does not use, and that are not here: Whole"),
    ("no such format", PART, ["--root", "Nothing"], False, "--root: there is no format Nothing (leave root empty to read the default format)"),
    ("the last one is a part", ENDIAN + "format Whole:\n    p :Part\nformat Part:\n    a :u8\n", [], False,
     "Part, the last format of the file, is a part of Whole; choose the format to read with --root or config.kaitai.root"),
]


def run(tool, source, args):
    r = subprocess.run([tool, "-i", source, *args], capture_output=True, timeout=60)
    return r.returncode, r.stdout.decode("utf-8", errors="replace"), r.stderr.decode("utf-8", errors="replace")


def main():
    tool, source = sys.argv[1:3]
    failures = []
    formats = {}  # 名前 -> [(種類, 行, 文言)]
    with open(source, encoding="utf-8") as f:
        for number, line in enumerate(f, 1):
            if m := re.match(r"format (\w+):", line):
                formats[m[1]] = []
                name = m[1]
            if formats and (m := re.search(r" # (!v|!|=) (.*)", line)):
                formats[name].append((m[1][0], number + (m[1] == "!v"), m[2]))
    for name, marks in formats.items():
        rc, out, err = run(tool, source, ["--root", name])
        refused = [(n, t) for kind, n, t in marks if kind == "!"]
        if refused:
            number, text = refused[0]
            # 文言の行の次に、`file:行:列` の行が来る。warning も同じ形で出る
            got = [(int(m[2]), m[1]) for m in re.finditer(r"^(.+)\n\S.*:(\d+):\d+:$", err, re.M) if ": warning: " not in m[1]]
            if rc == 0 or got != [(number, text)]:
                failures.append(f"{name}: expected line {number}: {text}, got exit {rc}: {err[:300]}")
            continue
        if rc != 0:
            failures.append(f"{name}: refused: {err[:300]}")
        lines = [line.strip().removeprefix("- ") for line in out.split("\n")]
        for _, _, text in marks:
            if text not in lines:
                failures.append(f"{name}: no line `{text}` in the .ksy")
    for name, text, args, written, want in ROOTS:
        with tempfile.NamedTemporaryFile("w", suffix=".bgn", encoding="utf-8") as f:
            f.write(text)
            f.flush()
            rc, out, err = run(tool, f.name, args)
        if (rc == 0) != written or want not in (out if written else err):
            failures.append(f"root, {name}: expected {want}, got exit {rc}: {(err or out)[:300]}")
    for f in failures:
        print("FAIL:", f)
    print(f"{len(formats)} formats, {len(ROOTS)} ways to choose a root: {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
