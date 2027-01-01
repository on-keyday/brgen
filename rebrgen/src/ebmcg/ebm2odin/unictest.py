#!/usr/bin/env python3
# Test logic for ebm2odin
import sys
import os
import re
import subprocess
import shutil
import fcntl
import pathlib as pl

import unictest_names
import unictest_report


# The compiler: odin on PATH, else the path in the environment variable ODIN
def find_odin():
    found = shutil.which("odin")
    if found:
        return found
    return os.environ.get("ODIN")


# One program for all the formats of the file: the compiler takes longer than the tests. Everything
# that the value, the output and a failure allocate has to be freed again: 30 if it is not. No core:fmt: it takes
# most of the time of an optimized build
def harness(source: str) -> str:
    decodes = re.findall(r"^decode_(\w+) :: proc\(data: \[\]u8, allocator", source, re.M)
    encodes = set(re.findall(r"^encode_(\w+) :: proc\(v: \^\w+, allocator", source, re.M))
    runs = ""
    cases = ""
    for i, name in enumerate(n for n in decodes if n in encodes):
        cases += f'\tcase "{name}":\n\t\treturn run_{i}(input)\n'
        runs += f"""
run_{i} :: proc(input: []u8) -> (encoded: []u8, code: int) {{
	obj, size, err := target.decode_{name}(input)
	if err != nil {{
		// nothing is left to free, so this frees nothing twice
		target.destroy_{name}(&obj)
		return nil, failed("Decode", err, 10)
	}}
	defer target.destroy_{name}(&obj)
	if size < 0 || size > len(input) {{
		os.write_string(os.stderr, "the size is out of the input\\n")
		return nil, 31
	}}
	out, encode_err := target.encode_{name}(&obj)
	if encode_err != nil {{
		return nil, failed("Encode", encode_err, 20)
	}}
	return out, 0
}}
"""
    return f"""package main

import "core:mem"
import "core:os"
import target "./target"

failed :: proc(what: string, err: target.Error, code: int) -> int {{
	kinds := [target.Error_Kind]string{{.Short_Input = "Short_Input", .Invalid = "Invalid", .Value = "Value", .Short_Output = "Short_Output", .Unsupported = "Unsupported"}}
	kind := "Allocator_Error"
	if failure, ok := err.(target.Failure); ok {{
		kind = kinds[failure.kind]
	}}
	text := target.error_text(err)
	defer delete(text)
	for part in ([]string{{what, " error: ", kind, ": ", text, "\\n"}}) {{
		os.write_string(os.stderr, part)
	}}
	return code
}}
{runs}
run :: proc(format: string, input: []u8) -> (encoded: []u8, code: int) {{
	switch format {{
{cases}	}}
	os.write_string(os.stderr, "the format has no decode and encode\\n")
	return nil, 1
}}

main :: proc() {{
	input, read_err := os.read_entire_file(os.args[1], context.allocator)
	if read_err != nil {{
		os.write_string(os.stderr, "cannot read the input\\n")
		os.exit(1)
	}}
	tracking: mem.Tracking_Allocator
	mem.tracking_allocator_init(&tracking, context.allocator)
	encoded: []u8
	code: int
	{{
		context.allocator = mem.tracking_allocator(&tracking)
		encoded, code = run(os.args[3], input)
		if code == 0 {{
			if os.write_entire_file(os.args[2], encoded) != nil {{
				os.write_string(os.stderr, "cannot write the output\\n")
				os.exit(1)
			}}
			delete(encoded)
		}}
	}}
	if len(tracking.allocation_map) != 0 || len(tracking.bad_free_array) != 0 {{
		os.write_string(os.stderr, "an allocation is not freed, or is freed twice\\n")
		os.exit(30)
	}}
	os.exit(code)
}}
"""


# The option sets: default keeps the checks of Odin (one that fails is a crash, not 10 nor 20), speed
# removes them (-no-bounds-check) and optimizes: the generated code must give the same results
# without them (ADR 0084)
def odin_flags(option_set: str) -> list[str]:
    if option_set == "speed":
        return ["-o:speed", "-no-bounds-check"]
    return []


# The program of a file is built once for all the inputs of the source: the first test builds
# it, and the others wait for it
def build(odin: str, target_file: pl.Path, option_set: str) -> tuple[pl.Path | None, str]:
    runner_dir = target_file.parent
    build_dir = runner_dir / f"odin_build_{option_set}"
    exe = build_dir / "test_main"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if exe.exists():
            return exe, ""
        if log.exists():
            return None, log.read_text()
        package = build_dir / "target"
        package.mkdir(exist_ok=True)
        shutil.copyfile(target_file, package / "target.odin")
        (build_dir / "main.odin").write_text(harness(target_file.read_text(encoding="utf-8")))
        cmd = [odin, "build", build_dir.as_posix(), f"-out:{exe.as_posix()}", *odin_flags(option_set)]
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
    OPTION_SET_NAME = sys.argv[5] if len(sys.argv) > 5 else "default"

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    odin = find_odin()
    if odin is None:
        unictest_report.fail("compile", "no odin on PATH and ODIN is not set", code=1)
        sys.exit(1)

    exe, errors = build(odin, pl.Path(TEST_TARGET_FILE).resolve(), OPTION_SET_NAME)
    if exe is None:
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    format_name = unictest_names.generated_name(TEST_TARGET_FILE, TEST_TARGET_FORMAT)
    print(f"\nRunning: {exe} {INPUT_FILE} {OUTPUT_FILE}", flush=True)
    proc = subprocess.run([exe.as_posix(), INPUT_FILE, OUTPUT_FILE, format_name], capture_output=True, text=True)
    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)
    if proc.returncode != 0:
        print(f"Test program failed with exit code {proc.returncode}")
        # The program prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20.
        # A check of Odin that fails (an index, a division) is a crash: not 10 nor 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
