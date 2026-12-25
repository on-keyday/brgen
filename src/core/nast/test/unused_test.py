#!/usr/bin/env python3
"""値を捨てている式の warning と、検査にならないこと。

使い方: unused_test.py <nast2go か nast2ts> <unused.bgn>

.bgn の `# ! 文言` の行に、その文言の warning がちょうど 1 つずつ出て、他の行には出ないこと。
捨てた式は検査として出ず、fn の呼び出しだけが残ること。
"""
import re
import subprocess
import sys


def main():
    tool, source = sys.argv[1:3]
    want = []
    with open(source, encoding="utf-8") as f:
        for number, line in enumerate(f, 1):
            if number > 2 and " # ! " in line:
                want.append((number, line.rstrip("\n").split(" # ! ", 1)[1]))
    run = subprocess.run([tool, source], capture_output=True, timeout=60)
    err = run.stderr.decode("utf-8", errors="replace")
    out = run.stdout.decode("utf-8", errors="replace")
    if run.returncode != 0:
        print(err)
        print("FAIL: exit code", run.returncode)
        return 1
    got = [(int(m[2]), m[1]) for m in re.finditer(r"warning: (.*)\n.*\.bgn:(\d+):\d+:", err)]
    failures = []
    if sorted(got) != sorted(want):
        failures.append(f"warnings\n  only expected: {sorted(set(want) - set(got))}\n  only reported: {sorted(set(got) - set(want))}")
    checks = set(re.findall(r"assertion failed: ([^\"\n]*)\"", out))
    expected = {"k.is_defined == true", "checks(x) == true", "x == 4", "available(o) || x != 7"}
    if checks != expected:
        failures.append(f"checks: {sorted(checks)}, expected {sorted(expected)}")
    for name in ("flag", "num"):
        if not re.search(rf"^\s+{name}\(\w+\.\w+\);?$", out, re.M):
            failures.append(f"the call of {name} is gone")
    for f in failures:
        print("FAIL:", f)
    print(f"{len(want)} warnings, {len(expected)} checks, {len(failures)} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
