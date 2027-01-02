#!/usr/bin/env python3
"""The text of an error names a field as the .bgn does (ADR 0074), also where the language does not take
the name: `Words.end` in Lua, not `Words.end_`, and `Words.type` in Rust, not `Words.r#type`.

This generates words.bgn with every generator in tool/ and looks at the string literals. Nothing is compiled.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/error_names/run.py [-l rust,lua]
"""

import argparse
import os
import pathlib as pl
import re
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
TOOLS = HERE.parent.parent / "tool"
NAMES = {"end", "type", "from", "self_len", "local", "val", "begin", "encode", "decode", ""}
# no text of an error, or another way to write it
SKIPPED = {"ascii", "json", "z3", "p4", "rmw"}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default="", help="default: all that are in tool/")
    args = parser.parse_args()
    env = {**os.environ, "LD_LIBRARY_PATH": os.pathsep.join([str(TOOLS), os.environ.get("LD_LIBRARY_PATH", "")])}
    languages = args.languages.split(",") if args.languages else sorted(p.stem[4:] for p in TOOLS.glob("ebm2*") if p.suffix in ("", ".exe"))
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        ebm = pl.Path(tmp) / "words.ebm"
        sp.run([TOOLS / "ebmgen", "-i", HERE / "words.bgn", "-o", ebm], check=True, capture_output=True, env=env)
        for language in languages:
            if language in SKIPPED:
                continue
            made = sp.run([TOOLS / f"ebm2{language}", "-i", ebm], capture_output=True, text=True, encoding="utf-8", env=env)
            if made.returncode != 0:
                print(f"FAIL {language}: the generator stops: {made.stderr[-300:]}")
                failed += 1
                continue
            paths = set(re.findall(r"[\"']Words(?:\.|::)([\w#`$'@]*)", made.stdout))
            wrong = sorted(paths - NAMES)
            failed += bool(wrong)
            print(f"{'FAIL' if wrong else 'PASS'} {language}: {len(paths)} names in texts" + (f", not of the .bgn: {wrong}" if wrong else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
