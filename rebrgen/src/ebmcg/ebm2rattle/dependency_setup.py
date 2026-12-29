#!/usr/bin/env python3
# The tests use rustc (1.87 or later, for unbounded_shl) without cargo and without crates. The
# compiler of Rattle is not installed here: it has no binary release (see check_with_rattle.py).
import subprocess


def main() -> None:
    subprocess.check_call(["rustc", "--version"])


if __name__ == "__main__":
    main()
