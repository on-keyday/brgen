#!/usr/bin/env python3
"""Check that the generators refuse what they must refuse.

cases.json lists a .bgn, the tool that must stop on it (src2json, ebmgen or ebm2<lang>, or a list of
ebm2<lang> that must all stop), a part of the message and, if the message gives it, the line.
Each tool of a case ends as one of:

  REFUSED    the tool stopped with the message (and the line)
  ACCEPTED   every tool went through: the refusal is gone (a regression, or the rule was lifted)
  DIFFERENT  a tool stopped, but another tool, or with another message or line

The exit code is 1 when a tool of a case is not REFUSED.

  python test/refused/run.py [--tool-dir tool] [--case <name>]...
"""

import argparse
import json
import os
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent


def run(cmd: list[str]) -> tuple[int, str]:
    env = dict(os.environ)
    tool_dir = str(pathlib.Path(cmd[0]).parent)
    env["LD_LIBRARY_PATH"] = tool_dir + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", env=env, timeout=120)
    except subprocess.TimeoutExpired:
        return -1, "timeout"
    return p.returncode, p.stdout + p.stderr


def first_error_line(output: str) -> str:
    for line in output.splitlines():
        if "error" in line.lower() and not line.lstrip().startswith("at "):
            return line.strip()
    lines = [l for l in output.splitlines() if l.strip()]
    return lines[0].strip() if lines else "(no output)"


def at_line(case: dict, source: pathlib.Path, output: str) -> bool:
    line = case["line"]
    # src2json and ebmgen: <file>:<line>:, a generator: (line <line>, column <column>)
    return any(mark in output for mark in (f"{source}:{line}:", f"{case['source']}:{line}:", f"(line {line},"))


def judge(case: dict, source: pathlib.Path, stopper: str, tool: str, output: str) -> tuple[str, str]:
    if stopper != tool:
        return "DIFFERENT", f"stopped by {stopper}, not {tool}: {first_error_line(output)}"
    if case["message"] not in output:
        return "DIFFERENT", f"{stopper} stopped with another message: {first_error_line(output)}"
    if "line" in case and not at_line(case, source, output):
        return "DIFFERENT", f"{stopper} stopped at another line than {case['line']}: {first_error_line(output)}"
    return "REFUSED", case["message"]


def check(case: dict, tool_dir: pathlib.Path, work: pathlib.Path) -> list[tuple[str, str, str]]:
    """Returns (tool, status, detail) for each tool of the case."""
    tools = case["tool"] if isinstance(case["tool"], list) else [case["tool"]]
    source = (HERE / case["source"]).resolve()
    ebm = work / (case["name"] + ".ebm")
    code, out = run([str(tool_dir / "ebmgen"), "-i", str(source), "-o", str(ebm)] + case.get("ebmgen_args", []))
    if code != 0:
        stopper = "src2json" if "src2json: error" in out else "ebmgen"
        return [(tool, *judge(case, source, stopper, tool, out)) for tool in tools]
    results = []
    for tool in tools:
        if not tool.startswith("ebm2"):
            results.append((tool, "ACCEPTED", f"ebmgen went through, but {tool} must stop"))
            continue
        code, out = run([str(tool_dir / tool), "-i", str(ebm)])
        if code == 0:
            results.append((tool, "ACCEPTED", f"{tool} generated the code"))
            continue
        results.append((tool, *judge(case, source, tool, tool, out)))
    return results


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--tool-dir", default=str(ROOT / "tool"))
    parser.add_argument("--case", action="append", default=[], help="only this case (repeatable)")
    args = parser.parse_args()
    cases = json.loads((HERE / "cases.json").read_text(encoding="utf-8"))
    if args.case:
        unknown = set(args.case) - {c["name"] for c in cases}
        if unknown:
            print(f"no such case: {', '.join(sorted(unknown))}", file=sys.stderr)
            return 2
        cases = [c for c in cases if c["name"] in args.case]
    tool_dir = pathlib.Path(args.tool_dir).resolve()
    counts: dict[str, int] = {}
    with tempfile.TemporaryDirectory(prefix="refused_") as tmp:
        for case in cases:
            for tool, status, detail in check(case, tool_dir, pathlib.Path(tmp)):
                counts[status] = counts.get(status, 0) + 1
                print(f"{status:9} {case['name']} ({tool}): {detail}", flush=True)
    print("total: " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())))
    return 0 if set(counts) <= {"REFUSED"} else 1


if __name__ == "__main__":
    sys.exit(main())
