#!/usr/bin/env python3
"""--safe-len-limit of ebm2go.

lens.bgn is generated with --safe-len-limit=4 into a Go package, with lens_test.go.in beside it,
and `go test` is run. It checks that:

- the generated code builds (the refusal is the error of the file, ADR 0074: invalid data at
  the path of the field, saying the length and the limit);
- the reader API reads a []byte of length 3 and 4 and refuses 5, with a seeking reader and with
  one that cannot seek, and the error is not a short input;
- a length over the limit is refused in a nested format and in an element of an array;
- what the limit is not for: elements wider than a byte, a string up to a terminator, and the
  slice API.
- a vector whose count comes from the input is made with room for a bounded count: a short input
  with the largest count (also nested) allocates less than 2 MB, with both APIs, and the
  elements and an empty vector (not nil) are as before.

The exit code is 1 when a test fails.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/go_safe_len/run.py [--keep]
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
EXE = ".exe" if os.name == "nt" else ""

PACKAGE = "lens"
LIMIT = 4  # the same as `limit` in lens_test.go.in


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--keep", action="store_true", help="keep the directory of the package")
    args = parser.parse_args()
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = str(TOOLS) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    work = pl.Path(tempfile.mkdtemp(prefix="go_safe_len_"))
    try:
        package = work / PACKAGE
        package.mkdir()
        (work / "go.mod").write_text("module gosafelen\n\ngo 1.24\n")
        ebm = work / "lens.ebm"
        sp.run([str(TOOLS / f"ebmgen{EXE}"), "-i", str(HERE / "lens.bgn"), "-o", str(ebm)],
               check=True, env=env, stdout=sp.DEVNULL)
        sp.run([str(TOOLS / f"ebm2go{EXE}"), "-i", str(ebm), f"--package={PACKAGE}", f"--safe-len-limit={LIMIT}",
                "-o", str(package / "lens.go")],
               check=True, env=env, stdout=sp.DEVNULL, stderr=sp.DEVNULL)
        # .in: not a .go file of the module of the repository
        shutil.copy(HERE / "lens_test.go.in", package / "lens_test.go")
        result = sp.run(["go", "test", f"./{PACKAGE}"], cwd=work, env=env, stdout=sp.PIPE, stderr=sp.STDOUT, text=True)
        print(result.stdout, end="")
        print("OK" if result.returncode == 0 else "FAIL")
        return 0 if result.returncode == 0 else 1
    finally:
        if args.keep:
            print(f"kept: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
