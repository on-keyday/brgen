#!/usr/bin/env python3
"""Checks what the modules of ebm2z3 find (ADR 0090): the shortest inputs, the branches, and the properties that do not hold.

Usage (from rebrgen/, after ebmgen and ebm2z3 are built into tool/, with the z3 module of Python):

    python test/z3_paths/run.py [-k TEXT]
"""

import argparse
import json
import pathlib as pl
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
TOOL = HERE.parent.parent / "tool"

# For each format: the shortest input for some of the ways that a decode ends, whose length is known and whose bytes
# can be others; the branches of decode; and the failures, as (the property and the place, the input or None).
CASES = {
    "select": {
        "format": "Select", "max_bytes": 9, "branches": (16, 16), "complete": True,
        "lengths": {"decode succeeds": 5, "INVALID: Select.magic: Assertion failed": 2, "INVALID: Select.decode: bad kind": 3,
                    "Select.decode: self.kind == Kind.number is true": 3, "Select.decode: read Select.x is read": 7},
        "failures": set(),
    },
    "length": {
        "format": "Length", "max_bytes": 9, "branches": (9, 9), "complete": True,
        # n = 0 is a length of -1
        "lengths": {"decode succeeds": 2, "INVALID: Length.data: length out of range: N": 1, "INVALID: Length.low: check failed: high >= low": 2},
        # third is a function that can fail (ADR 0057): it reports the index
        "failures": set(),
    },
    "length_unchecked": {
        # without that check it reads out of the range, and the tool must find it
        "source": "length", "ebmgen_flags": ["--no-function-check"],
        "format": "Length", "max_bytes": 9, "branches": (9, 9), "complete": True,
        "lengths": {"decode succeeds": 2, "INVALID: Length.data: length out of range: N": 1, "INVALID: Length.low: check failed: high >= low": 2},
        "failures": {"FAILURE fn third: IndexError"},
    },
    "tree": {
        # the lengths up to 5 in full
        "format": "Tree", "max_bytes": 5, "branches": (7, 7), "complete": True, "check": "roundtrip",
        "lengths": {"decode succeeds": 1, "INVALID: Tree.count: check failed: count <= 2": 1, "Tree.decode: var < int(self.count) is true": 1},
        "failures": set(),
    },
    "real": {
        "format": "Real", "max_bytes": 6, "branches": (6, 6), "complete": True,
        "lengths": {"decode succeeds": 4, "Real.decode: read Real.large is read": 5},
        # a signaling NaN becomes a quiet one
        "failures": {"FAILURE encode(decode(x)) != x: Real.value"},
    },
    "text": {
        "format": "Text", "max_bytes": 6, "branches": (6, 6), "complete": True,
        "lengths": {"decode succeeds": 2, "Text.decode: read Text.last is too short": 1},
        # encode refuses a text that has the end mark in it, and another end mark than the one of the format (ADR 0093)
        "failures": set(),
    },
    "text_unchecked": {
        # without those checks, encode writes them, and the tool must find it
        "source": "text", "flags": ["--no-terminator-check", "--no-literal-check"],
        "format": "Text", "max_bytes": 6, "branches": (6, 6), "complete": True,
        "lengths": {"decode succeeds": 2, "Text.decode: read Text.last is too short": 1},
        "failures": {"FAILURE decode(encode(v)) != v: Text.text (length)", "FAILURE decode(encode(v)) != v: Text.end (length)", "FAILURE decode(encode(v)) != v: Text.end"},
    },
}


def without_numbers(text: str) -> str:
    """var35 -> var: the number of a variable can change."""
    import re
    return re.sub(r"\bvar\d+", "var", text)


def explore(directory: pl.Path, name: str, arguments: list, source: str = "", flags: list = (), ebmgen_flags: list = ()) -> tuple:
    module, out = directory / f"{name}.py", directory / name
    sp.run([TOOL / "ebmgen", "-i", HERE / f"{source or name}.bgn", "-o", directory / f"{name}.ebm", *ebmgen_flags], check=True)
    sp.run([TOOL / "ebm2z3", "-i", directory / f"{name}.ebm", "-o", module, *flags], check=True, capture_output=True)
    done = sp.run([sys.executable, module, *arguments, "--out", out], capture_output=True, text=True, timeout=300)
    if done.returncode not in (0, 1):
        sys.exit(f"{name}: exit code {done.returncode}\n{done.stdout[-2000:]}\n{done.stderr[-2000:]}")
    return done, json.loads((out / "index.json").read_text(encoding="utf-8"))


def check(directory: pl.Path, name: str, case: dict) -> list:
    wrong = []
    done, found = explore(directory, name, [case["format"], "--max-bytes", str(case["max_bytes"]), "--time", "60", "--check", case.get("check", "roundtrip,build,fn")],
                          case.get("source", ""), case.get("flags", []), case.get("ebmgen_flags", []))
    inputs = {}
    for e in found["inputs"]:
        if e["input"] is not None:
            inputs.setdefault(without_numbers(e["reason"]), (len(e["input"]) // 2, e["shortest"]))
    for reason, length in case["lengths"].items():
        if inputs.get(reason) != (length, True):
            wrong.append(f"{reason}: {inputs.get(reason)}, not {(length, True)}")
    if tuple(found["branches"]["decode"]) != case["branches"]:
        wrong.append(f"branches of decode: {found['branches']['decode']}, not {case['branches']}")
    if found["complete"] != case["complete"]:
        wrong.append(f"complete: {found['complete']}")
    failures = {e["reason"] for e in found["inputs"] if e["reason"].startswith("FAILURE")}
    if failures != case["failures"]:
        wrong.append(f"failures: {sorted(failures)}, not {sorted(case['failures'])}")
    if done.returncode != (1 if case["failures"] else 0):
        wrong.append(f"exit code {done.returncode}")
    return wrong


def check_limits(directory: pl.Path) -> list:
    """What a limit hides is called unknown, and no input is called the shortest without a reason."""
    wrong = []
    done, found = explore(directory, "tree", ["Tree", "--max-bytes", "12", "--time", "5", "--max-steps", "12"])
    if found["complete"] or "is unknown" not in done.stdout or "gave up: more than 12 decisions in one run" not in done.stdout:
        wrong.append("a limit of decisions is not reported")
    done, found = explore(directory, "length", ["Length", "--min-bytes", "3", "--max-bytes", "4", "--time", "5"])
    if any(e["shortest"] for e in found["inputs"]):
        wrong.append("an input is called the shortest, but the shorter lengths were not looked at")
    # z3 gives up on the formulas of the floating point numbers within 1 ms
    done, found = explore(directory, "float_bits", ["FloatBits", "--min-bytes", "100", "--max-bytes", "100", "--time", "8", "--solver-ms", "1"], "../../src/test/float_bits")
    if found["complete"] or "is unknown" not in done.stdout and "unknown if it can be" not in done.stdout:
        wrong.append("a question that z3 gives up on is not reported as unknown")
    return wrong


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-k", default="", help="only the cases with this text in the name")
    args = parser.parse_args()
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        checks = {name: lambda name=name, case=case: check(pl.Path(tmp), name, case) for name, case in CASES.items()}
        checks["limits"] = lambda: check_limits(pl.Path(tmp))
        for name, call in checks.items():
            if args.k not in name:
                continue
            wrong = call()
            failed |= bool(wrong)
            print(f"{name}: " + ("ok" if not wrong else "; ".join(wrong)), flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
