#!/usr/bin/env python3
"""The vectors of the runtime of ebm2ada, by running them.

GNATprove proves the generated code against the contracts of Bgn.Vectors, Bgn.Object_Vectors and
Bgn.Byte_Vectors; the bodies, which use access types, are not proved. This program tries them: empty
ones, copies, the longest length, an index outside, every allocation refused once, and that
everything is freed once. There is one program for all of it; malloc and free are counted.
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


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="ada_runtime_") as tmp:
        work = pl.Path(tmp)
        ebm = work / "simple_vector.ebm"
        sp.run([TOOLS / "ebmgen", "-i", ROOT / "src/test/simple_vector.bgn", "-o", ebm], check=True, capture_output=True, cwd=ROOT)
        source = sp.run([TOOLS / "ebm2ada", "-i", ebm], check=True, capture_output=True, cwd=ROOT).stdout
        (work / "generated.ada").write_bytes(source)
        sp.run(["gnatchop", "-gnat2022", "-q", "-w", "generated.ada"], check=True, cwd=work)
        for name in ("memory.ads", "memory.adb", "vectors_test.adb"):
            shutil.copy(HERE / name, work)
        # without -gnata: the checks of the bodies themselves, not those of the preconditions
        sp.run(
            ["gnatmake", "-q", "-gnat2022", "-g", "-gnatwn", "vectors_test.adb", "-largs", "-Wl,--wrap=malloc", "-Wl,--wrap=free"],
            check=True,
            cwd=work,
        )
        return sp.run([work / "vectors_test"], timeout=60).returncode


if __name__ == "__main__":
    sys.exit(main())
