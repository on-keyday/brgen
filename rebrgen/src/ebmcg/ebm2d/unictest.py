#!/usr/bin/env python3
# Test logic for ebm2d
import sys
import os
import subprocess
import shutil
import fcntl
import pathlib as pl

import unictest_names
import unictest_report


# The compiler: ldc2 on PATH, else the path in the environment variable LDC2
def find_ldc2():
    found = shutil.which("ldc2")
    if found:
        return found
    return os.environ.get("LDC2")


def harness(format_name: str) -> str:
    return f"""import std.file : read, write;
import std.stdio : stderr;
import test_target;

int main(string[] args) {{
    auto input = cast(const(ubyte)[]) read(args[1]);
    {format_name} obj;
    try {{
        obj = {format_name}.decode(input);
    }}
    catch (BgnException e) {{
        stderr.writeln("Decode error: ", e.kind, ": ", e.msg);
        return 10;
    }}
    ubyte[] encoded;
    try {{
        encoded = obj.encode();
    }}
    catch (BgnException e) {{
        stderr.writeln("Encode error: ", e.kind, ": ", e.msg);
        return 20;
    }}
    write(args[2], encoded);
    return 0;
}}
"""


# The option sets: default keeps the checks of D (an Error is a crash, not 10 nor 20), release
# removes them (-release -boundscheck=off): the generated code must give the same results without
# them (ADR 0082)
def ldc_flags(option_set: str) -> list[str]:
    if option_set == "release":
        return ["-release", "-boundscheck=off"]
    return []


# The program of a format is built once for all the inputs of the source: the first test builds
# it, and the others wait for it
def build(ldc2: str, target_file: pl.Path, format_name: str, option_set: str) -> tuple[pl.Path | None, str]:
    runner_dir = target_file.parent
    build_dir = runner_dir / f"d_build_{option_set}_{format_name}"
    exe = build_dir / "test_main"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if exe.exists():
            return exe, ""
        if log.exists():
            return None, log.read_text()
        main_file = build_dir / "test_main.d"
        main_file.write_text(harness(unictest_names.generated_name(target_file, format_name)))
        source = build_dir / "test_target.d"
        shutil.copyfile(target_file, source)
        cmd = [ldc2, *ldc_flags(option_set), f"-of={exe.as_posix()}", f"-od={build_dir.as_posix()}",
               main_file.as_posix(), source.as_posix()]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True)
        for o in build_dir.glob("*.o"):
            o.unlink()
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

    ldc2 = find_ldc2()
    if ldc2 is None:
        unictest_report.fail("compile", "no ldc2 on PATH and LDC2 is not set", code=1)
        sys.exit(1)

    exe, errors = build(ldc2, pl.Path(TEST_TARGET_FILE).resolve(), TEST_TARGET_FORMAT, OPTION_SET_NAME)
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
        # An Error of D (a range error, a failed assert) is a crash: not 10 nor 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
