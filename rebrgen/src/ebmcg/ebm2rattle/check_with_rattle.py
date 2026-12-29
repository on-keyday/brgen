#!/usr/bin/env python3
"""Compile what ebm2rattle writes with Rattle itself, and run the round trips.

For a machine that has the compiler of Rattle (x86-64 Linux; to build it takes hours and 32 GiB of
memory, see rattle/README.md of its repository). Run it in rebrgen/, after ebmgen and ebm2rattle are built:

    python src/ebmcg/ebm2rattle/check_with_rattle.py --rattle <repository of Rattle>/rattle
    python src/ebmcg/ebm2rattle/check_with_rattle.py --rattle <...>/rattle --part 1/8
    python src/ebmcg/ebm2rattle/check_with_rattle.py --rattle <...>/rattle --target-input complex_case --print-stdout

The library is built once before that, in <repository of Rattle>/rattle:

    bazel build --output_groups=code //library/{core,os,access,heap,global,alloc,std}

It uses `rattle build --unproved`: the code is compiled and run, and nothing is proved. The tests are the
ones of the other generators (test/unictest_rattle.json): decode -> encode, and that no wrong input
panics. Other options go to script/unictest.py.
"""
import argparse
import os
import pathlib
import subprocess
import sys

LIBRARY = ["core", "os", "access", "heap", "global", "alloc", "std"]
HELLO = 'fn main() {\n    println!("ok");\n}\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--rattle", required=True, type=pathlib.Path, help="the rattle/ folder of the repository of Rattle")
    parser.add_argument("--compiler", type=pathlib.Path, help="the compiler (default: build/rattle in that folder)")
    parser.add_argument("--library", type=pathlib.Path, help="the folder of the built library (default: bazel-bin/library in that folder)")
    args, rest = parser.parse_known_args()
    compiler = (args.compiler or args.rattle / "build" / "rattle").resolve()
    library = (args.library or args.rattle / "bazel-bin" / "library").resolve()
    missing = [str(p) for p in [compiler, *(library / c / f"{c}.rti" for c in LIBRARY)] if not p.exists()]
    if missing:
        sys.exit("not found:\n  " + "\n  ".join(missing) + "\nBuild the compiler and the library first (see --help).")

    # a program without generated code first: if it fails, the setup is wrong and not ebm2rattle
    work = pathlib.Path("save/rattle_check")
    work.mkdir(parents=True, exist_ok=True)
    (work / "hello.rs").write_text(HELLO, encoding="utf-8")
    command = [str(compiler), "build", "--unproved", "--crate-name", "hello", "--output", "hello", "--library-crates", ",".join(LIBRARY)]
    command += [f"{c}={library / c / c}.rti" for c in LIBRARY] + ["hello=hello.rs,core,std"]
    built = subprocess.run(command, cwd=work, capture_output=True, text=True)
    if built.returncode != 0:
        sys.exit(f"Rattle cannot build a hello world:\n{' '.join(command)}\n{built.stdout}{built.stderr}")
    if subprocess.run(["./hello"], cwd=work, capture_output=True, text=True).stdout != "ok\n":
        sys.exit("the hello world built by Rattle does not print ok")

    env = {**os.environ, "EBM2RATTLE_COMPILER": str(compiler), "EBM2RATTLE_LIBRARY": str(library)}
    tests = [sys.executable, "script/unictest.py", "--config", "test/unictest_rattle.json", "--target-runner", "ebm2rattle", *rest]
    sys.exit(subprocess.run(tests, env=env).returncode)


if __name__ == "__main__":
    main()
