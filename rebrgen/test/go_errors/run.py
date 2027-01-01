#!/usr/bin/env python3
"""The errors of generated Go code (ADR 0074).

dns, websocket, elf and pcap of example/ are generated into one Go package, with errors_test.go.in
beside them, and `go test` is run. It checks that:

- the four files build in one package: each has its own unexported error type
  (errorOf<first format>), and no name collides;
- one interface of the user (BgnKind, BgnPath, BgnCheck, BgnOffset) sees the errors of all
  of them through errors.As;
- the kind, the path, the condition and the text of a short input (slice and reader), a check
  of decode and of encode, a check in a function, error(), a union, a value that does not fit
  in its bits, and a short output; errors.Is with io.ErrUnexpectedEOF and io.ErrShortBuffer;
  io.EOF as it is when nothing is read;
- BgnInvalidIfShort (the end of a range of a known length) turns a short input into invalid
  data, also through a wrapping error and from the helper of another file, and leaves the
  other kinds as they are. Which ranges do so is in test/range_short.

The exit code is 1 when a test fails.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/go_errors/run.py [--keep]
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

FORMATS = ["dns", "websocket", "elf", "pcap"]
PACKAGE = "two"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--keep", action="store_true", help="keep the directory of the package")
    args = parser.parse_args()
    env = dict(os.environ)
    env["LD_LIBRARY_PATH"] = str(TOOLS) + os.pathsep + env.get("LD_LIBRARY_PATH", "")
    work = pl.Path(tempfile.mkdtemp(prefix="go_errors_"))
    try:
        package = work / PACKAGE
        package.mkdir()
        (work / "go.mod").write_text("module goerrors\n\ngo 1.24\n")
        for name in FORMATS:
            ebm = work / f"{name}.ebm"
            sp.run([str(TOOLS / f"ebmgen{EXE}"), "-i", str(WORK_DIR / ".." / "example" / f"{name}.bgn"), "-o", str(ebm)],
                   check=True, env=env, stdout=sp.DEVNULL)
            sp.run([str(TOOLS / f"ebm2go{EXE}"), "-i", str(ebm), f"--package={PACKAGE}", "-o", str(package / f"{name}.go")],
                   check=True, env=env, stdout=sp.DEVNULL, stderr=sp.DEVNULL)
        # .in: not a .go file of the module of the repository
        shutil.copy(HERE / "errors_test.go.in", package / "errors_test.go")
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
