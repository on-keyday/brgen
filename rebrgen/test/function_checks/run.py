#!/usr/bin/env python3
"""The functions that ebmgen marks as ones that can fail, since they read what may not be there or divide by
what may be 0 (ADR 0057). What the generated code does is tested by the inputs of src/test/function_checks.bgn.

- In src/test/function_checks.bgn, each function fails_... is marked, and no function safe_... is.
- No other .bgn of example/, src/test and sample_app has such a function: marking one changes its declaration, so a
  new one is either written so that ebmgen sees it is safe, or listed in MARKED.
- In test/, only the .bgn of CALLED have one. What calls its functions by hand has to be changed with them.
- With --no-function-check none of them is marked, and each has a warning instead.

Usage (from rebrgen/, after ebmgen is built into tool/):

    python test/function_checks/run.py [-j 4]
"""

import argparse
import concurrent.futures
import pathlib as pl
import re
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
TEST = WORK_DIR / "src" / "test" / "function_checks.bgn"
NOTE = re.compile(r"([^/\s]+\.bgn):\d+: note: fn (\S+) can fail \((.*)\); a caller of it fails too")
WARNING = re.compile(r"([^/\s]+\.bgn):\d+: warning: fn (\S+) is not checked \(--no-function-check\): (.*)")
REASONS = ("index out of range", "not present", "division by zero", "the quotient does not fit", "the float does not fit")
MARKED: set[tuple[str, str]] = set()  # (source, function)
CALLED = {"ada_preconditions/needs.bgn", "ada_runtime/itself.bgn", "array_copy/failing.bgn", "array_copy/probe.bgn",
          "array_copy/read_only.bgn", "eval_order/order.bgn", "z3_paths/length.bgn"}


def ebmgen(source: pl.Path, *options: str) -> tuple[int, str]:
    with tempfile.TemporaryDirectory(prefix="function_checks_") as tmp:
        result = sp.run([WORK_DIR / "tool" / "ebmgen", "-i", source, "-o", pl.Path(tmp) / "out.ebm", *options],
                        capture_output=True, text=True, encoding="utf-8", errors="replace")
        return result.returncode, result.stderr


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-j", "--jobs", type=int, default=4)
    args = parser.parse_args()
    problems = []

    functions = set(re.findall(r"^\s*fn ((?:safe|fails)_\w+)\(", TEST.read_text(encoding="utf-8"), re.M))
    fails = {name for name in functions if name.startswith("fails_")}
    code, text = ebmgen(TEST)
    marked = {name for _, name, _ in NOTE.findall(text)}
    if code != 0 or marked != fails or not fails or fails == functions:
        problems.append(f"{TEST.name}: exit code {code}, not marked: {sorted(fails - marked)}, marked: {sorted(marked - fails)}\n{text if code else ''}")
    # a function that only calls another one has no check of its own
    own = {name for _, name, reason in NOTE.findall(text) if reason.startswith(REASONS)}
    code, text = ebmgen(TEST, "--no-function-check")
    warned = {name for _, name, _ in WARNING.findall(text)}
    if code != 0 or NOTE.findall(text) or warned != own:
        problems.append(f"{TEST.name} --no-function-check: exit code {code}, without a warning: {sorted(own - warned)}, with one: {sorted(warned - own)}\n{text}")

    tests = WORK_DIR / "test"
    called = {tests / name for name in CALLED}
    directories = (WORK_DIR.parent / "example", WORK_DIR / "src" / "test", WORK_DIR / "sample_app", tests)
    sources = [f for d in directories for f in sorted(d.rglob("*.bgn"))
               if f != TEST and f not in called and tests / "refused" not in f.parents]
    found = set()
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for code, text in pool.map(ebmgen, sources):
            if code != 0:
                continue  # refused for another reason
            for source, name, reason in NOTE.findall(text):
                if reason.startswith(REASONS):
                    found.add((source, name))
                    if (source, name) not in MARKED:
                        problems.append(f"{source}: fn {name} is marked now: {reason}")
    problems += [f"{source}: fn {name} is in MARKED and is not marked" for source, name in sorted(MARKED - found)]

    for problem in problems:
        print("FAIL", problem)
    print(f"{len(functions)} functions of {TEST.name}, {len(sources)} other .bgn: {len(problems)} failures")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
