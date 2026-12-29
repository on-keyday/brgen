#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2ada unictest.
# Invoked by CI before running unictest for this runner.
import shutil
import subprocess
import sys


def main() -> None:
    # unictest.py runs gnatmake and gnatchop from PATH
    gnatmake = shutil.which("gnatmake")
    if gnatmake and shutil.which("gnatchop"):
        subprocess.check_call([gnatmake, "--version"])
        return
    print("install GNAT with Ada 2022 (tested with 16.1) and put gnatmake and gnatchop on PATH")
    sys.exit(1)


if __name__ == "__main__":
    main()
