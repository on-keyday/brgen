#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2kotlin unictest.
# Invoked by CI before running unictest for this runner.
import shutil
import subprocess
import sys


def main() -> None:
    # unictest.py runs kotlinc from PATH (or the path in KOTLINC) and java. The Ubuntu images of GitHub
    # Actions have Kotlin; elsewhere, install it from https://kotlinlang.org/docs/command-line.html
    kotlinc = shutil.which("kotlinc")
    if kotlinc:
        subprocess.check_call([kotlinc, "-version"])
        return
    print("install Kotlin (2.0 or later) and a JDK, and put kotlinc on PATH, or set KOTLINC to its path")
    sys.exit(1)


if __name__ == "__main__":
    main()
