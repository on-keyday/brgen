#!/usr/bin/env python3
"""ebmgen gives the same EBM from the JSON AST as from the .bgn.

ebmgen takes the AST of a .bgn from libs2j as it is, or reads the JSON that src2json writes: the web
playground does that. A member of the AST that is not in the JSON, and that the loader does not make
again, is lost on the second way without an error. So each .bgn of example/ and src/test/ goes both
ways, and the two EBM must be the same bytes.

Each .bgn ends as one of:

  SAME       the same bytes
  REFUSED    both ways stopped (a .bgn that ebmgen or src2json does not take)
  DIFFERENT  other bytes, or only one way stopped

The exit code is 1 when a .bgn is DIFFERENT.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/json_ast/run.py [-j 4] [--tool-dir tool] [--src2json ../tool/src2json] [name.bgn ...]
"""

import argparse
import concurrent.futures
import os
import pathlib as pl
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
EXE = ".exe" if os.name == "nt" else ""


def run(tool: pl.Path, args: list, stdout=sp.DEVNULL) -> str:
    """Run a tool, with the libraries beside it. Returns "" or the first line of its error."""
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = str(tool.parent) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    try:
        p = sp.run([str(tool), *map(str, args)], stdout=stdout, stderr=sp.PIPE, env=env, timeout=300)
    except sp.TimeoutExpired:
        return "timeout"
    if p.returncode == 0:
        return ""
    lines = [x.strip() for x in p.stderr.decode(errors="replace").splitlines() if x.strip()]
    errors = [x for x in lines if "error: " in x.lower()]
    return (errors or lines or [f"exit code {p.returncode}"])[0]


def check(ebmgen: pl.Path, src2json: pl.Path, source: pl.Path) -> tuple[str, str]:
    with tempfile.TemporaryDirectory() as d:
        direct, through, ast = (pl.Path(d) / n for n in ("direct.ebm", "json.ebm", "ast.json"))
        direct_error = run(ebmgen, ["-i", source, "-o", direct])
        with ast.open("wb") as f:
            # the options of the web playground (web/dev/src/s2j/worker/src2json_worker.ts)
            json_error = run(src2json, [source, "--no-color", "--print-json", "--print-on-error"], f)
        json_error = json_error or run(ebmgen, ["-i", ast, "-o", through])
        if direct_error and json_error:
            return "REFUSED", direct_error if direct_error == json_error else f"from the .bgn: {direct_error}; from the JSON: {json_error}"
        if direct_error or json_error:
            return "DIFFERENT", f"from the .bgn: {direct_error or 'ok'}; from the JSON: {json_error or 'ok'}"
        a, b = direct.read_bytes(), through.read_bytes()
        if a != b:
            at = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
            return "DIFFERENT", f"{len(a)} bytes from the .bgn, {len(b)} from the JSON; the first other byte is at {at}"
    return "SAME", ""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-j", "--jobs", type=int, default=min(4, os.cpu_count() or 1))
    parser.add_argument("--tool-dir", type=pl.Path, default=pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool")))
    parser.add_argument("--src2json", type=pl.Path, default=WORK_DIR.parent / "tool" / f"src2json{EXE}")
    parser.add_argument("names", nargs="*", help="only the .bgn files with these names")
    args = parser.parse_args()
    ebmgen, src2json = args.tool_dir.resolve() / f"ebmgen{EXE}", args.src2json.resolve()
    for tool in (ebmgen, src2json):
        if not tool.exists():
            print(f"{tool} is not there", file=sys.stderr)
            return 1
    sources = sorted((WORK_DIR.parent / "example").rglob("*.bgn")) + sorted((WORK_DIR / "src" / "test").rglob("*.bgn"))
    if args.names:
        sources = [s for s in sources if s.name in args.names]
    if not sources:
        print("no .bgn", file=sys.stderr)
        return 1
    # the large ones first, so that none of them is left alone at the end
    sources.sort(key=lambda s: -s.stat().st_size)
    count = {"SAME": 0, "REFUSED": 0, "DIFFERENT": 0}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for source, (result, note) in zip(sources, pool.map(lambda s: check(ebmgen, src2json, s), sources)):
            count[result] += 1
            if result != "SAME":
                print(f"{result:9} {source.relative_to(WORK_DIR.parent).as_posix()}: {note}", flush=True)
    print(", ".join(f"{k} {v}" for k, v in count.items()))
    return 1 if count["DIFFERENT"] else 0


if __name__ == "__main__":
    sys.exit(main())
