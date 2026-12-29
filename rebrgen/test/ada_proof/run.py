#!/usr/bin/env python3
"""How much of the code of ebm2ada GNATprove proves, for every source of the unictest inputs.

For each source this generates the package, runs gnatprove on it (not on the runtime Bgn; --runtime
does that), and counts the checks that are not proved by their kind. A source is

  PROVED     every check is proved
  UNPROVED   some are not
  OFF        the package is not in SPARK (its first lines say why)
  REFUSED    ebmgen or ebm2ada stops with an error
  ERROR      gnatprove stops with an error: the code breaks a rule of SPARK
  TIME       gnatprove did not end within --limit seconds

This is a measurement: the exit code is 1 only if a prover does not start (gnatprove itself reports
that as "not proved"), or for an ERROR.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/ada_proof/run.py [-j 3] [--level 1] [--limit 300] [-k TEXT] [--part i/n] [--json FILE] [--runtime]
"""

import argparse
import collections
import json
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

ROOT = pl.Path(__file__).resolve().parent.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", ROOT / "tool"))
PROJECT = """project Proof is
   for Object_Dir use "obj";
   package Compiler is
      for Default_Switches ("Ada") use ("-gnat2022", "-gnatws");
   end Compiler;
end Proof;
"""
# a function and a call of it that each of the provers can do alone
PROBE = """package Probe with SPARK_Mode is
   function Next (X : Integer) return Integer is (X + 1) with Pre => X < 100, Post => Next'Result > X;
end Probe;
"""
PROVERS = ("cvc5", "z3", "altergo")
# "medium: precondition might fail\n--> bgn_format.adb:12:3\n   12 |  the line"
MESSAGE = re.compile(r"^ ?(low|medium|high|check|error): (.*)\n--> ([^\s:]+):(\d+):\d+\n(?:.*\| *(.*))?", re.M)


def gnatprove(directory: pl.Path, unit: str, args: list, limit: float) -> str:
    # a session of its own: a timeout must stop the provers, too
    p = sp.Popen(["gnatprove", "-P", "proof.gpr", "-u", unit, *args], cwd=directory, stdout=sp.PIPE, stderr=sp.STDOUT, text=True, start_new_session=True)
    try:
        return p.communicate(timeout=limit)[0]
    except sp.TimeoutExpired:
        os.killpg(p.pid, 9)
        p.communicate()
        raise


def check_provers() -> bool:
    ok = True
    for prover in PROVERS:
        with tempfile.TemporaryDirectory(prefix="ada_proof_") as tmp:
            d = pl.Path(tmp)
            (d / "obj").mkdir()
            (d / "proof.gpr").write_text(PROJECT)
            (d / "probe.ads").write_text(PROBE)
            out = gnatprove(d, "probe.ads", [f"--prover={prover}", "--level=1", "--report=all"], 120)
            if MESSAGE.search(out) or "error" in out.lower():
                print(f"the prover {prover} does not prove X + 1 > X: does it start?\n{out}")
                ok = False
    return ok


def checks_of(directory: pl.Path) -> int:
    summary = directory / "obj/gnatprove/gnatprove.out"
    found = re.search(r"^Total +(\d+)", summary.read_text(), re.M) if summary.exists() else None
    return int(found[1]) if found else 0


def prove(source: str, args) -> dict:
    start = time.monotonic()
    result = {"source": source, "checks": 0, "unproved": []}
    with tempfile.TemporaryDirectory(prefix="ada_proof_") as tmp:
        d = pl.Path(tmp)
        (d / "obj").mkdir()
        (d / "proof.gpr").write_text(PROJECT)
        path = pl.Path(source.replace("$WORK_DIR", str(ROOT)))
        made = sp.run([TOOLS / "ebmgen", "-i", path, "-o", d / "g.ebm"], cwd=ROOT, capture_output=True)
        if made.returncode == 0:
            made = sp.run([TOOLS / "ebm2ada", "-i", d / "g.ebm"], cwd=ROOT, capture_output=True)
        if made.returncode != 0:
            return result | {"state": "REFUSED"}
        (d / "g.ada").write_bytes(made.stdout)
        sp.run(["gnatchop", "-gnat2022", "-q", "-w", "g.ada"], cwd=d, check=True)
        off = re.search(r"^--  Not in SPARK: (.*)", (d / "bgn_format.ads").read_text(), re.M)
        if off:
            return result | {"state": "OFF", "why": off[1]}
        unit = "bgn_format.adb" if (d / "bgn_format.adb").exists() else "bgn_format.ads"
        try:
            out = gnatprove(d, unit, [f"--level={args.level}", "-j1", "--report=fail"], args.limit)
        except sp.TimeoutExpired:
            return result | {"state": "TIME", "seconds": round(time.monotonic() - start)}
        for m in MESSAGE.finditer(out):
            if m[1] == "error" or not m[3].startswith("bgn.a"):
                result["unproved"].append({"severity": m[1], "kind": re.sub(r'"[^"]*"', '"_"', m[2]), "line": int(m[4]), "text": m[5] or ""})
        result["checks"] = checks_of(d)
        error = any(u["severity"] == "error" for u in result["unproved"]) or (not result["checks"] and "error" in out)
        if error and not result["unproved"]:
            result["unproved"].append({"severity": "error", "kind": out.strip()[-200:], "line": 0, "text": ""})
        result["state"] = "ERROR" if error else "UNPROVED" if result["unproved"] else "PROVED"
        result["seconds"] = round(time.monotonic() - start)
        return result


def prove_runtime(args) -> None:
    with tempfile.TemporaryDirectory(prefix="ada_proof_") as tmp:
        d = pl.Path(tmp)
        (d / "obj").mkdir()
        (d / "proof.gpr").write_text(PROJECT)
        sp.run([TOOLS / "ebmgen", "-i", ROOT / "src/test/simple_vector.bgn", "-o", d / "g.ebm"], cwd=ROOT, check=True, capture_output=True)
        (d / "g.ada").write_bytes(sp.run([TOOLS / "ebm2ada", "-i", d / "g.ebm"], cwd=ROOT, check=True, capture_output=True).stdout)
        sp.run(["gnatchop", "-gnat2022", "-q", "-w", "g.ada"], cwd=d, check=True)
        out = gnatprove(d, "bgn.adb", [f"--level={args.level}", f"-j{args.jobs}", "--report=fail"], 1800)
        found = MESSAGE.findall(out)
        print(f"Bgn: {checks_of(d)} checks, {len(found)} not proved")
        for severity, text, file, line, code in found:
            print(f"  {severity}: {text} ({file}:{line}: {code})")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-j", "--jobs", type=int, default=3, help="sources at the same time")
    parser.add_argument("--level", type=int, default=1, help="of gnatprove: 0 (fast) to 4")
    parser.add_argument("--limit", type=float, default=300, help="seconds for one source")
    parser.add_argument("-k", default="", help="only the sources with this text in the name")
    parser.add_argument("--part", default="1/1", help="i/n: one of n parts of the sources")
    parser.add_argument("--json", type=pl.Path)
    parser.add_argument("--runtime", action="store_true", help="the runtime Bgn instead of the sources")
    args = parser.parse_args()
    if shutil.which("gnatprove") is None:
        print("no gnatprove on PATH")
        return 1
    if not check_provers():
        return 1
    if args.runtime:
        prove_runtime(args)
        return 0
    inputs = [i for f in ("inputs.json", "inputs_utf8.json") for i in json.loads((ROOT / "test" / f).read_text())]
    index, count = (int(x) for x in args.part.split("/"))
    sources = [s for s in dict.fromkeys(i["source"] for i in inputs) if args.k in s][index - 1 :: count]
    results = []
    with ThreadPoolExecutor(args.jobs) as pool:
        for r in pool.map(lambda s: prove(s, args), sources):
            results.append(r)
            print(f"{r['state']:9} {r['source'].split('/')[-1]}: {r['checks']} checks, {len(r['unproved'])} not proved, {r.get('seconds', 0)} s", flush=True)
            if args.json:
                args.json.write_text(json.dumps(results, indent=1))
    kinds = collections.defaultdict(list)
    for r in results:
        for u in r["unproved"]:
            kinds[f"{u['severity']}: {u['kind']}"].append(f"{r['source'].split('/')[-1]} {u['text'][:160]}")
    print(f"\n{len(results)} sources, --level={args.level}, at most {args.limit:.0f} s each")
    for state, n in collections.Counter(r["state"] for r in results).most_common():
        print(f"  {state}: {n}")
    print(f"  checks: {sum(r['checks'] for r in results)}, not proved: {sum(len(r['unproved']) for r in results)}")
    for kind, places in sorted(kinds.items(), key=lambda k: -len(k[1])):
        print(f"{len(places):5} in {len({p.split()[0] for p in places})} sources  {kind}\n        e.g. {places[0]}")
    return 1 if any(r["state"] == "ERROR" for r in results) else 0


if __name__ == "__main__":
    sys.exit(main())
