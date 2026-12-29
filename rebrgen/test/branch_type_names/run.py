#!/usr/bin/env python3
"""The names of the enums behind fields with a type per branch, in Rust (ADR 0044).

Such an enum was `Variant73`, a number that changes with any edit of the .bgn. probe.rs writes the
names of names.bgn in a program, with and without --zero-copy, and with an unrelated format in
front, which moves every number. A name that is taken twice stops the generators: test/refused
(branch_type_name_taken).

    python test/branch_type_names/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
TOOLS = HERE.parent.parent / "tool"
EXE = ".exe" if os.name == "nt" else ""
FRONT = "format InFront:\n    k :u8\n    if k == 1:\n        v :u8\n    else:\n        v :u32\n\n"


def run(cmd: list, env: dict, **kw) -> subprocess.CompletedProcess:
    p = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, env=env, **kw)
    if p.returncode != 0:
        raise RuntimeError("{} failed:\n{}".format(cmd[0], (p.stdout + p.stderr)[:1200]))
    return p


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--keep", action="store_true", help="keep the generated code and the programs")
    args = parser.parse_args()
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = str(TOOLS) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    work = pl.Path(tempfile.mkdtemp(prefix="branch_type_names_"))
    text = (HERE / "names.bgn").read_text(encoding="utf-8")
    failed = 0
    for source, content in (("names", text), ("moved", FRONT + text)):
        (work / f"{source}.bgn").write_text(content, encoding="utf-8")
        for flags in ([], ["--zero-copy"]):
            name = source + "".join(flags).replace("--", "_").replace("-", "_")
            try:
                run([TOOLS / f"ebmgen{EXE}", "-i", work / f"{source}.bgn", "-o", work / f"{source}.ebm"], env)
                code = run([TOOLS / f"ebm2rust{EXE}", "-i", work / f"{source}.ebm", *flags], env).stdout
                (work / f"{name}.rs").write_text(code, encoding="utf-8")
                build_env = {**env, "NAMES_RS": str(work / f"{name}.rs")}
                run(["rustc", "--edition=2021", HERE / "probe.rs", "-o", work / f"{name}{EXE}"], build_env)
                run([work / f"{name}{EXE}"], env)
                print("PASS", name)
            except RuntimeError as e:
                failed += 1
                print("FAIL", name, e)
    if args.keep:
        print("kept:", work)
    else:
        shutil.rmtree(work)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
