#!/usr/bin/env python3
"""Checks that a generator does not go through the same expression again and again.

Equal expressions and statements are one in the EBM, so in nested conditions the number of ways to
one of them grows exponentially. An analysis that follows each way takes 34 s for
src/test/available_type.bgn (ebm2elixir did), and one that visits each of them once takes 0.2 s.
unictest gives up after 60 s of time, which a fast machine does not reach: this limits the CPU
time, which does not depend on what else the machine does.

A generator that refuses the file (another exit code than 0) is shown and is not a failure:
unictest looks at that.

Usage (from rebrgen/, after the tools are built into tool/; not on Windows):

    python test/generate_time/run.py [-l elixir,dart] [--limit SECONDS]
"""

import argparse
import os
import pathlib as pl
import resource
import signal
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
TOOLS = WORK_DIR / "tool"
SOURCES = ["src/test/available_type.bgn"]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", help="default: every ebm2<language> in tool/")
    parser.add_argument("--limit", type=int, default=10, help="seconds of CPU time")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    languages = args.languages.split(",") if args.languages else sorted(p.name[4:] for p in TOOLS.glob("ebm2*") if p.is_file())
    if not languages:
        print(f"no ebm2<language> in {TOOLS}")
        return 1

    def limit():
        resource.setrlimit(resource.RLIMIT_CPU, (args.limit, args.limit + 1))

    failed = 0
    with tempfile.TemporaryDirectory(prefix="generate_time_") as dir:
        for source in SOURCES:
            ebm = pl.Path(dir) / "source.ebm"
            sp.run([TOOLS / "ebmgen", "-i", WORK_DIR / source, "-o", ebm], check=True, capture_output=True)
            for lang in languages:
                before = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime
                r = sp.run([TOOLS / f"ebm2{lang}", "-i", ebm], stdout=sp.DEVNULL, stderr=sp.DEVNULL, preexec_fn=limit)
                seconds = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime - before
                slow = r.returncode in (-signal.SIGXCPU, -signal.SIGKILL)
                failed += slow
                result = f"FAIL more than {args.limit} s" if slow else f"PASS {seconds:.2f} s" if r.returncode == 0 else f"refused, exit code {r.returncode}"
                print(f"{lang:10} {source} {result}")
    print(f"failed: {failed}" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
