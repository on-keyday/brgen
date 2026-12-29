#!/usr/bin/env python3
"""Checks that a generator does not go through the same expression again and again.

Equal expressions and statements are one in the EBM, so in nested conditions the number of ways to
one of them grows exponentially. An analysis that follows each way takes 34 s for
src/test/available_type.bgn (ebm2elixir did), and one that visits each of them once takes 0.2 s.
unictest gives up after 60 s of time, which a fast machine does not reach: this limits the CPU
time, which does not depend on what else the machine does.

A walk that doubles its time with each level can still be fast enough for one file. So a format with
`x ? a : b` in one another is made at two depths too: the time may grow with the size of the file,
and not with the number of ways through it (2^12 times as many at the greater depth).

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
DEPTHS = (12, 24)
# The file is twice as large at the greater depth, and a pass over all pairs of levels takes four times
# as long. The seconds are for what is too short to be measured.
MOST_TIMES = 6
MOST_MORE = 0.5


def nested(depth: int) -> str:
    """A length, an assignment and a result of a function, each `a == 1 ? x : a == 2 ? y : ..`"""

    def chain(value):
        return "".join(f"a == {i} ? {value(i)} : " for i in range(1, depth + 1)) + value(0)

    return f"""format Nested:
    a :u8
    n ::= {chain(lambda i: f"u32({i})")}
    data :[n]u8
    fn pick() -> u8:
        x := u8(0)
        x = {chain(lambda i: f"u8({i})")}
        return {chain(lambda i: f"x + u8({i})" if i else "x")}
    last :[pick()]u8
"""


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

        def to_ebm(source: pl.Path, name: str) -> pl.Path:
            ebm = pl.Path(dir) / f"{name}.ebm"
            sp.run([TOOLS / "ebmgen", "-i", source, "-o", ebm], check=True, capture_output=True, preexec_fn=limit)
            return ebm

        def generate(lang: str, ebm: pl.Path) -> tuple[float, str]:
            """The CPU time, and what is wrong or "" """
            before = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime
            r = sp.run([TOOLS / f"ebm2{lang}", "-i", ebm], stdout=sp.DEVNULL, stderr=sp.DEVNULL, preexec_fn=limit)
            seconds = resource.getrusage(resource.RUSAGE_CHILDREN).ru_utime - before
            if r.returncode in (-signal.SIGXCPU, -signal.SIGKILL):
                return seconds, f"FAIL more than {args.limit} s"
            return seconds, "" if r.returncode == 0 else f"refused, exit code {r.returncode}"

        for source in SOURCES:
            ebm = to_ebm(WORK_DIR / source, "source")
            for lang in languages:
                seconds, wrong = generate(lang, ebm)
                failed += wrong.startswith("FAIL")
                print(f"{lang:10} {source} {wrong or f'PASS {seconds:.2f} s'}", flush=True)

        ebms = []
        for depth in DEPTHS:
            bgn = pl.Path(dir) / f"nested{depth}.bgn"
            bgn.write_text(nested(depth))
            ebms.append(to_ebm(bgn, f"nested{depth}"))
        for lang in languages:
            (short, wrong), (long, wrong_long) = (generate(lang, ebm) for ebm in ebms)
            result = wrong or wrong_long
            if not result:
                slow = long > short * MOST_TIMES + MOST_MORE
                result = f"{'FAIL' if slow else 'PASS'} {short:.2f} s, {long:.2f} s"
            failed += result.startswith("FAIL")
            print(f"{lang:10} ?: nested {DEPTHS[0]} and {DEPTHS[1]} deep {result}", flush=True)
    print(f"failed: {failed}" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
