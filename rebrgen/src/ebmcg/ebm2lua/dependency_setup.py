#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2lua unictest.
# Invoked by CI before running unictest for this runner.
#
# Pick one (or combine) as needed:
#   - mise:   write mise.toml next to this file, then
#             subprocess.check_call(["mise", "install"], cwd=HERE)
#   - apt:    subprocess.check_call(["sudo", "apt-get", "install", "-y", "<pkg>"])
#   - curl:   download a release tarball and extract
#
# Replace the placeholder body when real dependencies appear.
import pathlib
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).parent


def main() -> None:
    # unictest.py runs lua5.4 or lua from PATH (or the path in LUA)
    if shutil.which("lua5.4") or shutil.which("lua"):
        print("lua is already installed")
        return
    if sys.platform != "linux" or not shutil.which("apt-get"):
        print("install Lua 5.3 or later and put lua5.4 or lua on PATH, or set LUA to its path")
        sys.exit(1)
    subprocess.check_call(["sudo", "apt-get", "update"])
    subprocess.check_call(["sudo", "apt-get", "install", "-y", "lua5.4"])


if __name__ == "__main__":
    main()
