#!/usr/bin/env python3
"""The C code of ebm2c split into a header and a source (--output-mode=header and =source).

For each .bgn: the header, and the source made with --include-header=<the header>, so that the
source is a .c of its own. Two other .c files include the header: one takes the address of every
function the header declares (a function declared and never defined is then a link error), the
other calls one of them. The three are compiled apart, linked, and run.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/c_split/run.py [--all] [--keep] [FILE.bgn ...]

Without files it uses FILES (a few formats with bit fields, unions, recursive formats, input.map,
input = data, a state); --all uses every .bgn of ../example and src/test that ebm2c generates.
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))

FILES = [
    "../example/websocket.bgn",  # bit fields, input.map, a union
    "../example/dns.bgn",  # bit fields, vectors of formats
    "../example/tls/tls.bgn" if (WORK_DIR / "../example/tls/tls.bgn").exists() else "../example/bson.bgn",
    "src/test/input_from_bytes.bgn",  # input = data
    "src/test/subrange_offset.bgn",  # a format with a state
    "src/test/nested_match_field.bgn",  # unions
    "src/test/union_fixed_array.bgn",
]


class Failure(Exception):
    pass


def call(cmd, cwd=None):
    p = sp.run([str(c) for c in cmd], cwd=cwd, capture_output=True, text=True, errors="replace")
    if p.returncode != 0:
        raise Failure((p.stderr + p.stdout).strip())
    return p.stdout


def declared_functions(header: str) -> list:
    """The names of the functions that the header declares (a line `<type> name(<params>);`)"""
    names = []
    for line in header.splitlines():
        if not line.rstrip().endswith(");") or line[:1] in ("", " ", "\t", "#", "/", "}") or line.startswith(("typedef", "static", "return")):
            continue
        text = line.rstrip()[:-1]  # without ;
        depth = 0
        for i in range(len(text) - 1, -1, -1):  # the ( that matches the last )
            depth += {")": 1, "(": -1}.get(text[i], 0)
            if depth == 0:
                break
        j = i
        while j > 0 and text[j - 1] not in " \t*()":  # a name may have any letter (example/ast_step/step9.bgn)
            j -= 1
        if j < i:
            names.append(text[j:i])
    return names


def check(bgn: pl.Path, work: pl.Path) -> str:
    stem = "f"
    ebm = work / f"{stem}.ebm"
    call([TOOLS / "ebmgen", "-i", bgn, "-o", ebm])
    call([TOOLS / "ebm2c", "-i", ebm, "--output-mode=header", "-o", work / f"{stem}.h"])
    call([TOOLS / "ebm2c", "-i", ebm, "--output-mode=source", f"--include-header={stem}.h", "-o", work / f"{stem}.c"])
    names = declared_functions((work / f"{stem}.h").read_text())
    if not names:
        return "no function"
    refs = ",\n".join(f"    (void (*)(void))&{n}" for n in names)
    (work / "refs.c").write_text(f'#include "{stem}.h"\nvoid (*ebm_refs[])(void) = {{\n{refs}\n}};\n'
                                 f"extern int other(void);\nint main(void) {{ return other() + (ebm_refs[0] == 0); }}\n")
    (work / "other.c").write_text(f'#include "{stem}.h"\nint other(void) {{ return &{names[0]} == 0; }}\n')
    cc = [shutil.which("clang") or "clang", "-std=c11", "-c", "-w"]
    for c in (f"{stem}.c", "refs.c", "other.c"):
        call(cc + [c, "-o", c + ".o"], cwd=work)
    call([shutil.which("clang") or "clang", f"{stem}.c.o", "refs.c.o", "other.c.o", "-o", "main"], cwd=work)
    call([work / "main"], cwd=work)
    return f"{len(names)} functions"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("files", nargs="*")
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    if args.files:
        files = [pl.Path(f).resolve() for f in args.files]
    elif args.all:
        files = sorted((WORK_DIR.parent / "example").rglob("*.bgn")) + sorted((WORK_DIR / "src" / "test").glob("*.bgn"))
    else:
        files = [(WORK_DIR / f).resolve() for f in FILES]
    root = pl.Path(tempfile.mkdtemp(prefix="c_split_"))
    failed, skipped = [], 0
    try:
        for i, bgn in enumerate(files):
            work = root / str(i)
            work.mkdir()
            try:
                call([TOOLS / "ebmgen", "-i", bgn, "-o", work / "f.ebm"])
                call([TOOLS / "ebm2c", "-i", work / "f.ebm", "-o", work / "check.h"])  # ebm2c refuses some formats
            except Failure:
                if args.all:
                    skipped += 1
                    continue
                raise
            try:
                print(f"OK   {bgn.relative_to(WORK_DIR.parent)}: {check(bgn, work)}", flush=True)
            except Failure as e:
                failed.append(bgn)
                print(f"FAIL {bgn.relative_to(WORK_DIR.parent)}: {str(e)[:2000]}", flush=True)
    finally:
        if args.keep:
            print(f"work directory: {root}")
        else:
            shutil.rmtree(root)
    if skipped:
        print(f"skipped {skipped} files that ebm2c does not generate")
    print(f"failed: {len(failed)}" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
