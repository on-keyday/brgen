#!/usr/bin/env python3
# Test logic for ebm2nim
import sys
import os
import subprocess
import shutil
import fcntl
import pathlib as pl

import unictest_names
import unictest_report


# The compiler: nim on PATH, else the path in the environment variable NIM
def find_nim():
    found = shutil.which("nim")
    if found:
        return found
    return os.environ.get("NIM")


def harness(format_name: str) -> str:
    return f"""import std/os
import test_target

let args = commandLineParams()
let input = readFile(args[0])
var obj: {format_name}
try:
    obj = {format_name}.decode(input)[0]
except BgnError as e:
    stderr.writeLine("Decode error: " & $e.kind & ": " & e.msg)
    quit(10)
var encoded: seq[byte]
try:
    encoded = obj.encode()
except BgnError as e:
    stderr.writeLine("Encode error: " & $e.kind & ": " & e.msg)
    quit(20)
# writeFile of an empty seq[byte] fails in Nim 2.4.4 (it takes the address of the first byte)
var output = newString(encoded.len)
for i, b in encoded: output[i] = char(b)
writeFile(args[1], output)
"""


# The option sets: default keeps the checks of Nim (a Defect is a crash, not 10 nor 20), danger
# removes them (-d:danger): the generated code must give the same results without them
def nim_flags(option_set: str) -> list[str]:
    if option_set == "danger":
        return ["-d:danger"]
    return []


# The program of a format is built once for all the inputs of the source: the first test builds
# it, and the others wait for it
def build(nim: str, target_file: pl.Path, format_name: str, option_set: str) -> tuple[pl.Path | None, str]:
    runner_dir = target_file.parent
    build_dir = runner_dir / f"nim_build_{option_set}_{format_name}"
    exe = build_dir / "test_main"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if exe.exists():
            return exe, ""
        if log.exists():
            return None, log.read_text()
        main_file = build_dir / "test_main.nim"
        main_file.write_text(harness(unictest_names.generated_name(target_file, format_name)))
        source = build_dir / "test_target.nim"
        shutil.copyfile(target_file, source)
        cache = build_dir / "nimcache"
        cmd = [nim, "c", "--hints:off", "--warnings:off", f"--nimcache:{cache.as_posix()}", *nim_flags(option_set),
               f"-o:{exe.as_posix()}", main_file.as_posix()]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True)
        shutil.rmtree(cache, ignore_errors=True)
        if proc.returncode != 0 or not exe.exists():
            log.write_text(proc.stdout + proc.stderr)
            return None, proc.stdout + proc.stderr
        return exe, ""


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]
    OPTION_SET_NAME = sys.argv[5] if len(sys.argv) > 5 else "default"

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    nim = find_nim()
    if nim is None:
        unictest_report.fail("compile", "no nim on PATH and NIM is not set", code=1)
        sys.exit(1)

    exe, errors = build(nim, pl.Path(TEST_TARGET_FILE).resolve(), TEST_TARGET_FORMAT, OPTION_SET_NAME)
    if exe is None:
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    print(f"\nRunning: {exe} {INPUT_FILE} {OUTPUT_FILE}", flush=True)
    proc = subprocess.run([exe.as_posix(), INPUT_FILE, OUTPUT_FILE], capture_output=True, text=True)
    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)
    if proc.returncode != 0:
        print(f"Test program failed with exit code {proc.returncode}")
        # The program prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20.
        # A Defect (an overflow, an index out of range) is a crash: not 10 nor 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
