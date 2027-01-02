#!/usr/bin/env python3
"""The arrays whose encode does not notice the string that ends them (ADR 0093): ebmgen warns of each.

known.txt has all of them in example/, src/test and test/. A new one, or one that is no longer there,
makes this fail; after a look at it, write the file again with --update.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/terminator_warning/run.py [--update] [--ebmgen PATH] [-j N]
"""

import argparse
import concurrent.futures
import os
import pathlib as pl
import re
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
KNOWN = HERE / "known.txt"
WARNING = re.compile(r"^(.+?):(\d+): warning: (field .+?): encode does not notice the string that ends the array \((.*?)\) when", re.M)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--update", action="store_true", help="write known.txt")
    parser.add_argument("--ebmgen", type=pl.Path, default=WORK_DIR / "tool" / "ebmgen")
    parser.add_argument("-j", "--jobs", type=int, default=2)
    args = parser.parse_args()
    repo = WORK_DIR.parent
    env = {**os.environ, "LD_LIBRARY_PATH": os.pathsep.join(
        [str(args.ebmgen.resolve().parent), str(WORK_DIR / "tool"), str(repo / "tool"), os.environ.get("LD_LIBRARY_PATH", "")])}
    # every .bgn that can have such an array or import one: the others are not run
    sources = [f for d in (repo / "example", WORK_DIR / "src" / "test", WORK_DIR / "test") for f in sorted(d.rglob("*.bgn"))]
    sources = [f for f in sources if re.search(r"\[\.\.\]|\bimport\b|config\.import", f.read_text(encoding="utf-8", errors="replace"))]
    with tempfile.TemporaryDirectory() as tmp:
        def warnings(numbered):
            i, f = numbered
            r = sp.run([args.ebmgen, "-i", f, "-o", pl.Path(tmp) / f"{i}.ebm"], capture_output=True, text=True, errors="replace", stdin=sp.DEVNULL, env=env)
            # the line is left out: it moves with each edit above it
            return [f"{os.path.relpath(pl.Path(file).resolve(), repo)}: {field} ({mark})" for file, _, field, mark in WARNING.findall(r.stderr + r.stdout)]
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            got = sorted({w for found in pool.map(warnings, enumerate(sources)) for w in found})
    if args.update:
        KNOWN.write_text("".join(w + "\n" for w in got), encoding="utf-8")
    known = KNOWN.read_text(encoding="utf-8").splitlines()
    for w in got:
        if w not in known:
            print(f"new: {w}")
    for w in known:
        if w not in got:
            print(f"gone: {w}")
    print(f"{len(sources)} sources, {len(got)} arrays, {len(known)} known")
    return got != known


if __name__ == "__main__":
    sys.exit(main())
