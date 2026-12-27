#!/usr/bin/env python3
"""展開できない generic format を、場所つきの誤りで断ること。

使い方: refused_generics_test.py <nast2go か nast2ts> <testdata/generics>

.bgn ごとに `# ! 文言` の行が 1 つある。その行の場所とその文言で断られ、出力が無いこと。
"""
import pathlib
import subprocess
import sys


def main():
    tool, directory = sys.argv[1:3]
    failures = []
    sources = sorted(pathlib.Path(directory).glob("*.bgn"))
    for source in sources:
        lines = source.read_text(encoding="utf-8").splitlines()
        number, line = next((n, s) for n, s in enumerate(lines, 1) if " # ! " in s)
        message = line.split(" # ! ", 1)[1]
        run = subprocess.run([tool, "-i", str(source)], capture_output=True, timeout=30)
        err = run.stderr.decode("utf-8", errors="replace")
        if run.returncode == 0 or run.stdout:
            failures.append(f"{source.name}: not refused")
        elif message not in err or f"{source.name}:{number}:" not in err:
            failures.append(f"{source.name}: expected line {number}: {message}\n{err}")
    for f in failures:
        print("FAIL:", f)
    if not sources:
        print("FAIL: no .bgn in", directory)
        return 1
    print(f"{len(sources) - len(failures)} of {len(sources)} refused as expected")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
