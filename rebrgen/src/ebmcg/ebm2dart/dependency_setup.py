#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2dart unictest.
# Invoked by CI before running unictest for this runner.
import shutil
import subprocess
import sys


def main() -> None:
    # unictest.py runs dart from PATH (or the path in DART). Install the SDK from
    # https://dart.dev/get-dart (3.3 or later: the enums are extension types)
    dart = shutil.which("dart")
    if dart:
        subprocess.check_call([dart, "--version"])
        return
    print("install the Dart SDK (3.3 or later), and put dart on PATH, or set DART to its path")
    sys.exit(1)


if __name__ == "__main__":
    main()
