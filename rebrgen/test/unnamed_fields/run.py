#!/usr/bin/env python3
"""Every field of the generated code that the .bgn does not name is in the unnamed_fields of --test-info.

The tests that compare generators (cross_language, kaitai_decode) leave those fields out by that list. A
format with the same unnamed field twice (`:"\\0"` in tftp.bgn) has one statement and an alias of it, and
the alias has a name of its own (unnamed2): the list once missed it.

This generates each .bgn of example/ and src/test/ with ebm2python and looks at the attributes of
`self` that are unnamed<k> or field<id> (the holder of a union). Nothing is run.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/unnamed_fields/run.py [-j 2] [name.bgn ...]
"""

import argparse
import concurrent.futures as cf
import json
import os
import pathlib as pl
import re
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
TOOLS = WORK_DIR / "tool"
UNNAMED = re.compile(r"\bself\.(unnamed\d+_*|field\d+)\b")


def check(number: int, source: pl.Path, tmp: pl.Path, env: dict) -> tuple[str, str]:
    """('PASS' | 'FAIL' | 'REFUSED', text)"""
    base = tmp / str(number)
    made = sp.run([TOOLS / "ebmgen", "-i", source, "-o", f"{base}.ebm"], capture_output=True, env=env)
    if made.returncode != 0:
        return "REFUSED", "ebmgen"
    made = sp.run([TOOLS / "ebm2python", "-i", f"{base}.ebm", "--test-info", f"{base}.json"],
                  capture_output=True, text=True, encoding="utf-8", env=env)
    if made.returncode != 0:
        return "REFUSED", "ebm2python"
    listed = set(json.loads(pl.Path(f"{base}.json").read_text(encoding="utf-8")).get("unnamed_fields", []))
    used = set(UNNAMED.findall(made.stdout))
    missing = sorted(used - listed)
    if missing:
        return "FAIL", f"in the code, not in unnamed_fields: {missing}"
    return "PASS", f"{len(used)} unnamed"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("sources", nargs="*", help="default: every .bgn of example/ and src/test/")
    args = parser.parse_args()
    env = {**os.environ, "LD_LIBRARY_PATH": os.pathsep.join([str(TOOLS), os.environ.get("LD_LIBRARY_PATH", "")])}
    if args.sources:
        sources = [pl.Path(s).resolve() for s in args.sources]
    else:
        sources = sorted((WORK_DIR.parent / "example").rglob("*.bgn")) + sorted((WORK_DIR / "src" / "test").rglob("*.bgn"))
    counts = {"PASS": 0, "FAIL": 0, "REFUSED": 0}
    with tempfile.TemporaryDirectory() as tmp, cf.ThreadPoolExecutor(args.jobs) as pool:
        results = pool.map(lambda ns: (ns[1], check(ns[0], ns[1], pl.Path(tmp), env)), enumerate(sources))
        for source, (status, text) in results:
            counts[status] += 1
            if status == "FAIL":
                print(f"FAIL {source.relative_to(WORK_DIR.parent)}: {text}")
    print(", ".join(f"{k} {v}" for k, v in counts.items()))
    return 1 if counts["FAIL"] else 0


if __name__ == "__main__":
    sys.exit(main())
