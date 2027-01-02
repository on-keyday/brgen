#!/usr/bin/env python3
"""The errors of generated C++ code (ADR 0074).

dns, websocket and bgp of example/ are generated into headers, and errors_test.cpp is built with
them twice: as it is, and with BRGEN_ERROR_DETAIL. It checks that:

- the three headers build in one program: the runtime of the errors (brgen::rt) is defined once;
- the kind (brgen::rt::error_kind) and the text "<path>: <what>" of a short input, a check of
  decode and of encode, a check in a function, error(), a union, a value that does not fit in its
  bits, a short output, and a check of another file;
- a short input in a range of a known length is invalid data, and one where the range goes out of
  the input stays a short input (bgp: Capability.four_octet_as);
- brgen::rt::invalid_if_short and keep_short, and that they leave the other kinds as they are;
- errors that the generated code did not make (futils, another category, lib 0x101) have no kind;
- with BRGEN_ERROR_DETAIL: brgen::rt::ErrorDetail with the path, the bytes that are missing, and
  the offset (-1 where it is not known, and " (at offset N)" in the text where it is), also inside of
  `x :T(input = data)` (src/test/input_from_bytes_offset.bgn), where it counts from the input, not
  from data;
- the error of a function that can fail is the error of the decode or the encode that calls it, with
  its kind and its path (src/test/failing_function.bgn, ADR 0057).

The exit code is 1 when a test fails.

Usage (from rebrgen/, after the tools are built into tool/; futils is FUTILS_DIR of the environment or of build_config.json):

    python test/cpp_errors/run.py [--keep]
"""

import argparse
import json
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))
EXE = ".exe" if os.name == "nt" else ""

FORMATS = ["dns", "websocket", "bgp"]
# `x :T(input = data)` where the position of the input is counted, and functions that can fail
SOURCES = [WORK_DIR / ".." / "example" / f"{name}.bgn" for name in FORMATS] + [WORK_DIR / "src" / "test" / f"{name}.bgn" for name in ("input_from_bytes_offset", "failing_function")]
MODES = [[], ["-DBRGEN_ERROR_DETAIL"]]


def futils_include() -> pl.Path:
    # FUTILS_DIR of the environment (CI), or of build_config.json as test/cross_language
    futils = pl.Path(os.environ.get("FUTILS_DIR") or json.loads((WORK_DIR / "build_config.json").read_text())["FUTILS_DIR"])
    futils = futils if futils.is_absolute() else WORK_DIR / futils
    return next(p for p in (futils / "src/include", futils / "include") if p.is_dir())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--keep", action="store_true", help="keep the directory of the headers")
    args = parser.parse_args()
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = str(TOOLS) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    include = futils_include()
    work = pl.Path(tempfile.mkdtemp(prefix="cpp_errors_"))
    failed = False
    try:
        for source in SOURCES:
            name = source.stem
            ebm = work / f"{name}.ebm"
            sp.run([str(TOOLS / f"ebmgen{EXE}"), "-i", str(source), "-o", str(ebm)], check=True, env=env, stdout=sp.DEVNULL)
            with open(work / f"{name}.hpp", "w") as out:
                sp.run([str(TOOLS / f"ebm2cpp{EXE}"), "-i", str(ebm)], check=True, env=env, stdout=out, stderr=sp.DEVNULL)
        for mode in MODES:
            exe = work / f"errors_test{EXE}"
            build = sp.run([shutil.which("clang++") or "clang++", "-std=gnu++20", f"-I{work}", f"-I{include}", *mode,
                            str(HERE / "errors_test.cpp"), "-o", str(exe)], stdout=sp.PIPE, stderr=sp.STDOUT, text=True)
            if build.returncode != 0:
                print(build.stdout, end="")
                print(f"build failed: {' '.join(mode) or 'default'}")
                failed = True
                continue
            result = sp.run([str(exe)], stdout=sp.PIPE, stderr=sp.STDOUT, text=True)
            print(result.stdout, end="")
            failed |= result.returncode != 0
        print("FAIL" if failed else "OK")
        return 1 if failed else 0
    finally:
        if args.keep:
            print(f"kept: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
