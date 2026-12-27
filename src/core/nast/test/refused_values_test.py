#!/usr/bin/env python3
"""生成器が、場所つきの理由で断ること。断る行の無い宣言は、生成すること。

使い方: refused_values_test.py <nast2go か nast2ts> <refused_values.bgn>

`# ! 文言` の行に、その場所と文言の skipped がちょうど 1 つずつ出て、他の行には出ないこと。
`# ? 文言` の行の宣言は、場所の付かないその文言で断られること。
"""
import re
import subprocess
import sys


def main():
    tool, source = sys.argv[1:3]
    want = {}
    names = []
    with open(source, encoding="utf-8") as f:
        for number, line in enumerate(f, 1):
            if m := re.match(r"(?:format|enum| +\w+ :\[\d+\]format) (\w+):", line):
                names.append(m[1])
            if names and " # ? " in line:
                want[names[-1]] = line.rstrip("\n").split(" # ? ", 1)[1]
            elif names and " # ! " in line:
                want[names[-1]] = (number, line.rstrip("\n").split(" # ! ", 1)[1])
    run = subprocess.run([tool, "-i", source], capture_output=True, timeout=60)
    err = run.stderr.decode("utf-8", errors="replace")
    out = run.stdout.decode("utf-8", errors="replace")
    if run.returncode != 0:
        print(err)
        print("FAIL: exit code", run.returncode)
        return 1
    got = {}
    for m in re.finditer(r": skipped (\w+): (?:(\d+):\d+: )?(.*)", err):
        got[m[1]] = (int(m[2]), m[3]) if m[2] else m[3]
    failures = []
    for name in names:
        if got.get(name) != want.get(name):
            failures.append(f"{name}: expected {want.get(name)}, got {got.get(name)}")
        made = re.search(rf"^(?:type|export (?:const|class|interface|type)) {name}\b", out, re.M) is not None
        if made == (name in want):
            failures.append(f"{name}: {'generated' if made else 'not generated'}")
    if len(re.findall(": skipped ", err)) != len(want):
        failures.append(f"stderr:\n{err}")
    for f in failures:
        print("FAIL:", f)
    print(f"{len(names)} declarations, {len(want)} refused, {len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
