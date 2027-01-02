#!/usr/bin/env python3
# Installs the z3 module of Python, which the symbolic part of the modules of ebm2z3 needs.
# Invoked by CI before running unictest for this runner.
import importlib.util
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).parent


def main() -> None:
    if importlib.util.find_spec("z3") is not None:
        print("z3 is installed")
        return
    subprocess.check_call([sys.executable, "-m", "pip", "install", "--break-system-packages", "--no-deps",
                           "--require-hashes", "-r", str(HERE / "requirements.txt")])


if __name__ == "__main__":
    main()
