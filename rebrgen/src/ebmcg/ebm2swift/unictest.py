#!/usr/bin/env python3
# Test logic for ebm2swift
import sys
import os
import subprocess
import shutil
import fcntl
import json
import pathlib as pl

import unictest_compile
import unictest_names
import unictest_report


# The compiler: swiftc on PATH, else the path in the environment variable SWIFTC
def find_swiftc():
    found = shutil.which("swiftc")
    if found:
        return found
    return os.environ.get("SWIFTC")


def harness(format_name: str) -> str:
    return f"""import Foundation

let args = CommandLine.arguments
let input = [UInt8](FileManager.default.contents(atPath: args[1]) ?? Foundation.Data())
let object: {format_name}
do {{
    object = try {format_name}.decode(input).value
}} catch {{
    // the kind is not in the text of a BgnError
    let kind = (error as? BgnError).map {{ "\\($0.kind): " }} ?? ""
    FileHandle.standardError.write("Decode error: \\(kind)\\(error)\\n".data(using: .utf8)!)
    exit(10)
}}
let encoded: [UInt8]
do {{
    encoded = try object.encode()
}} catch {{
    let kind = (error as? BgnError).map {{ "\\($0.kind): " }} ?? ""
    FileHandle.standardError.write("Encode error: \\(kind)\\(error)\\n".data(using: .utf8)!)
    exit(20)
}}
_ = FileManager.default.createFile(atPath: args[2], contents: Foundation.Data(encoded))
"""


# The test of a format as a function: the code of harness, for the program of all the formats
def harness_function(index: int, format_name: str) -> str:
    body = harness(format_name).split("let args = CommandLine.arguments\n", 1)[1]
    body = "".join("    " + line + "\n" if line else "\n" for line in body.splitlines())
    return f"func bgnTest{index}(_ args: [String]) {{\n{body}}}\n"


# One program for all the formats of the source: the third argument names the format
def harness_all(names: list[tuple[str, str]]) -> str:
    code = "import Foundation\n\n"
    for i, (_, generated) in enumerate(names):
        code += harness_function(i, generated) + "\n"
    code += "let args = CommandLine.arguments\nswitch args[3] {\n"
    for i, (format_name, _) in enumerate(names):
        code += f'case {json.dumps(format_name)}:\n    bgnTest{i}(args)\n'
    code += 'default:\n    FileHandle.standardError.write("no test of the format \\(args[3])\\n".data(using: .utf8)!)\n    exit(2)\n}\n'
    return code


def swiftc_command(swiftc: str, build_dir: pl.Path, exe: pl.Path, main_file: pl.Path, source: pl.Path) -> list[str]:
    return [swiftc, "-Onone", "-module-cache-path", (build_dir / "module_cache").as_posix(),
            "-o", exe.as_posix(), main_file.as_posix(), source.as_posix()]


# The program of all the formats of the source, built once for all its inputs: the first test
# builds it, and the others wait for it. None if it does not compile: each format is built alone
# then, so that a format that does not compile fails only its own inputs, as before.
def build_all(swiftc: str, target_file: pl.Path, formats: list[str]) -> pl.Path | None:
    build_dir = target_file.parent / "swift-build-all-formats"
    exe = build_dir / "test_main"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if exe.exists():
            return exe
        if log.exists():
            return None
        names = [(f, unictest_names.generated_name(target_file, f)) for f in formats]
        main_file = build_dir / "main.swift"
        main_file.write_text(harness_all(names))
        source = build_dir / "test_target.swift"
        shutil.copyfile(target_file, source)
        cmd = swiftc_command(swiftc, build_dir, exe, main_file, source)
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True)
        shutil.rmtree(build_dir / "module_cache", ignore_errors=True)
        if proc.returncode != 0 or not exe.exists():
            log.write_text(proc.stdout + proc.stderr)
            return None
        return exe


# The program of a format is built once for all the inputs of the source: the first test builds
# it, and the others wait for it
def build(swiftc: str, target_file: pl.Path, format_name: str) -> tuple[pl.Path | None, str]:
    runner_dir = target_file.parent
    build_dir = runner_dir / f"swift_build_{format_name}"
    exe = build_dir / "test_main"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if exe.exists():
            return exe, ""
        if log.exists():
            return None, log.read_text()
        main_file = build_dir / "main.swift"
        main_file.write_text(harness(unictest_names.generated_name(target_file, format_name)))
        source = build_dir / "test_target.swift"
        shutil.copyfile(target_file, source)
        cmd = swiftc_command(swiftc, build_dir, exe, main_file, source)
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True)
        shutil.rmtree(build_dir / "module_cache", ignore_errors=True)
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

    swiftc = find_swiftc()
    if swiftc is None:
        unictest_report.fail("compile", "no swiftc on PATH and SWIFTC is not set", code=1)
        sys.exit(1)

    target_file = pl.Path(TEST_TARGET_FILE).resolve()
    args = [INPUT_FILE, OUTPUT_FILE]
    exe = None
    formats = unictest_compile.candidate_formats(target_file.parent, TEST_TARGET_FORMAT)
    if formats is not None and len(formats) > 1:
        exe = build_all(swiftc, target_file, formats)
        if exe is not None:
            args.append(TEST_TARGET_FORMAT)
        else:
            print(f"UNICTEST_COMPILE_ONCE: the program of the {len(formats)} formats of the source does not compile; building {TEST_TARGET_FORMAT} alone", flush=True)
    if exe is None:
        exe, errors = build(swiftc, target_file, TEST_TARGET_FORMAT)
    if exe is None:
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    print(f"\nRunning: {exe} {' '.join(args)}", flush=True)
    proc = subprocess.run([exe.as_posix()] + args, capture_output=True, text=True)
    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)
    if proc.returncode != 0:
        print(f"Test program failed with exit code {proc.returncode}")
        # The program prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20.
        # A trap (an overflow, an index out of range) is a crash: not 10 nor 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
