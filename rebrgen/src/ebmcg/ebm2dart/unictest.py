#!/usr/bin/env python3
# Test logic for ebm2dart
import sys
import os
import subprocess
import shutil
import fcntl
import pathlib as pl

import unictest_names
import unictest_report


# The SDK: dart on PATH, else the path in the environment variable DART
def find_dart():
    found = shutil.which("dart")
    if found:
        return found
    return os.environ.get("DART")


def harness(format_name: str) -> str:
    return f"""import 'dart:io';
import 'test_target.dart';

void main(List<String> args) {{
    final input = File(args[0]).readAsBytesSync();
    final {format_name} obj;
    try {{
        obj = {format_name}.decode(input).$1;
    }} catch (e) {{
        stderr.writeln("Decode error: ${{e is BgnException ? '${{e.kind.name}}: ' : ''}}$e");
        exit(10);
    }}
    final List<int> encoded;
    try {{
        encoded = obj.encode();
    }} catch (e) {{
        stderr.writeln("Encode error: ${{e is BgnException ? '${{e.kind.name}}: ' : ''}}$e");
        exit(20);
    }}
    File(args[1]).writeAsBytesSync(encoded);
}}
"""


# The program of a format is built once for all the inputs of the source: the first test builds
# it, and the others wait for it
def build(dart: str, target_file: pl.Path, format_name: str) -> tuple[pl.Path | None, str]:
    runner_dir = target_file.parent
    build_dir = runner_dir / f"dart_build_{format_name}"
    exe = build_dir / "test_main.exe"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if exe.exists():
            return exe, ""
        if log.exists():
            return None, log.read_text()
        main_file = build_dir / "test_main.dart"
        main_file.write_text(harness(unictest_names.generated_name(target_file, format_name)))
        source = build_dir / "test_target.dart"
        shutil.copyfile(target_file, source)
        # --suppress-analytics: the analytics of the dart command write to $HOME, which may not be writable
        cmd = [dart, "--suppress-analytics", "compile", "exe", "-o", exe.as_posix(), main_file.as_posix()]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True)
        if proc.returncode != 0 or not exe.exists():
            log.write_text(proc.stdout + proc.stderr)
            return None, proc.stdout + proc.stderr
        return exe, ""


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    dart = find_dart()
    if dart is None:
        unictest_report.fail("compile", "no dart on PATH and DART is not set", code=1)
        sys.exit(1)

    exe, errors = build(dart, pl.Path(TEST_TARGET_FILE).resolve(), TEST_TARGET_FORMAT)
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
        # The program prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
