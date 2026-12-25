#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2php unictest.
# Invoked by CI before running unictest for this runner.
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).parent


def main() -> None:
    # unictest.py runs php from PATH (or the path in PHP). The generated code needs PHP 8.1 or later.
    if shutil.which("php"):
        print("php is already installed")
        return
    if sys.platform != "linux" or not shutil.which("apt-get"):
        print("install PHP 8.1 or later and put php on PATH, or set PHP to its path")
        sys.exit(1)
    subprocess.check_call(["sudo", "apt-get", "update"])
    subprocess.check_call(["sudo", "apt-get", "install", "-y", "php-cli"])


if __name__ == "__main__":
    main()
