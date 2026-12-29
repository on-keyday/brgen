#!/usr/bin/env python3
"""The vectors of the runtime of ebm2ada, by running them.

GNATprove proves the generated code against the contracts of Bgn.Vectors, Bgn.Object_Vectors and
Bgn.Byte_Vectors; the bodies, which use access types, are not proved. This program tries them: empty
ones, copies, the longest length, an index outside, every allocation refused once, and that
everything is freed once; malloc and free are counted. A second program assigns a value to a part of
itself, and the other way (itself.bgn).
"""

import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", ROOT / "tool"))


def run(work: pl.Path, bgn: pl.Path, package: str, program: str, checks: list) -> int:
    work.mkdir()
    sp.run([TOOLS / "ebmgen", "-i", bgn, "-o", work / "source.ebm"], check=True, capture_output=True, cwd=ROOT)
    source = sp.run([TOOLS / "ebm2ada", "-i", work / "source.ebm", f"--package-name={package}"], check=True, capture_output=True, cwd=ROOT).stdout
    (work / "generated.ada").write_bytes(source)
    sp.run(["gnatchop", "-gnat2022", "-q", "-w", "generated.ada"], check=True, cwd=work)
    for name in ("memory.ads", "memory.adb", f"{program}.adb"):
        shutil.copy(HERE / name, work)
    sp.run(
        ["gnatmake", "-q", "-gnat2022", "-g", "-gnatwn", *checks, f"{program}.adb", "-largs", "-Wl,--wrap=malloc", "-Wl,--wrap=free"],
        check=True,
        cwd=work,
    )
    return sp.run([work / program], timeout=60).returncode


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="ada_runtime_") as tmp:
        work = pl.Path(tmp)
        # without -gnata: the checks of the bodies themselves, not those of the preconditions
        vectors = run(work / "vectors", ROOT / "src/test/simple_vector.bgn", "Bgn_Format", "vectors_test", [])
        itself = run(work / "itself", HERE / "itself.bgn", "Itself", "itself_test", ["-gnata"])
        return 1 if vectors or itself else 0


if __name__ == "__main__":
    sys.exit(main())
