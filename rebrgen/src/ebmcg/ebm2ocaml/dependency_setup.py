#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2ocaml unictest.
# Invoked by CI before running unictest for this runner.
# unictest.py compiles with `ocamlfind ocamlopt` and the standard library only (ADR 0077).
import shutil
import subprocess


def main() -> None:
    if not shutil.which("ocamlfind") or not shutil.which("ocamlopt"):
        subprocess.check_call(["sudo", "apt-get", "update"])
        subprocess.check_call(["sudo", "apt-get", "install", "-y", "ocaml-nox", "ocaml-findlib"])
    subprocess.check_call(["ocamlfind", "ocamlopt", "-version"])


if __name__ == "__main__":
    main()
