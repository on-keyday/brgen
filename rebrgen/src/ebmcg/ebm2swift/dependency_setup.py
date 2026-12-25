#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2swift unictest.
# Invoked by CI before running unictest for this runner.
import shutil
import subprocess
import sys


def main() -> None:
    # unictest.py runs swiftc from PATH (or the path in SWIFTC). The Ubuntu images of GitHub
    # Actions have Swift; elsewhere, install it from https://www.swift.org/install/
    swiftc = shutil.which("swiftc")
    if swiftc:
        subprocess.check_call([swiftc, "--version"])
        return
    print("install Swift (5.5 or later) and put swiftc on PATH, or set SWIFTC to its path")
    sys.exit(1)


if __name__ == "__main__":
    main()
