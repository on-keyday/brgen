#!/usr/bin/env python3
# Test logic for ebm2kotlin
import sys
import os
import subprocess
import shutil
import fcntl
import pathlib as pl

import unictest_compile
import unictest_names
import unictest_report


# The compiler: kotlinc on PATH, else the path in the environment variable KOTLINC
def find_kotlinc():
    found = shutil.which("kotlinc")
    if found:
        return found
    return os.environ.get("KOTLINC")


# The compiler starts once per program, so the JVM has no time to profit from the optimizing
# compiler and the parallel GC: without them a compile takes about half the CPU time.
def kotlinc_env() -> dict[str, str]:
    env = dict(os.environ)
    env.setdefault("JAVA_OPTS", "-Xmx1g -XX:TieredStopAtLevel=1 -XX:+UseSerialGC")
    return env


# The kind of an error is not in its text: it is printed in front
def harness(format_name: str) -> str:
    return f"""import kotlin.system.exitProcess

fun main(args: Array<String>) {{
    val input = java.io.File(args[0]).readBytes()
    val obj = try {{
        {format_name}.decode(input).first
    }} catch (e: Throwable) {{
        System.err.println("Decode error: ${{(e as? BgnException)?.let {{ "${{it.kind}}: " }} ?: ""}}$e")
        exitProcess(10)
    }}
    val encoded = try {{
        obj.encode()
    }} catch (e: Throwable) {{
        System.err.println("Encode error: ${{(e as? BgnException)?.let {{ "${{it.kind}}: " }} ?: ""}}$e")
        exitProcess(20)
    }}
    java.io.File(args[1]).writeBytes(encoded)
}}
"""


# The test of a format as a function: the main of harness, for the program of all the formats
def harness_function(index: int, format_name: str) -> str:
    main = harness(format_name).split("fun main(args: Array<String>) {", 1)[1]
    return f"fun bgnTest{index}(args: Array<String>) {{" + main


# One program for all the formats of the source: the third argument names the format
def harness_all(names: list[tuple[str, str]]) -> str:
    code = "import kotlin.system.exitProcess\n\n"
    for i, (_, generated) in enumerate(names):
        code += harness_function(i, generated) + "\n"
    code += "fun main(args: Array<String>) {\n    when (args[2]) {\n"
    for i, (format_name, _) in enumerate(names):
        code += f'        "{format_name}" -> bgnTest{i}(args)\n'
    code += '        else -> {\n            System.err.println("no test of the format ${args[2]}")\n            exitProcess(2)\n        }\n'
    code += "    }\n}\n"
    return code


# The program of all the formats of the source, built once for all its inputs: the first test
# builds it, and the others wait for it. None if it does not compile: each format is built alone
# then, so that a format that does not compile fails only its own inputs, as before.
def build_all(kotlinc: str, target_file: pl.Path, formats: list[str]) -> pl.Path | None:
    build_dir = target_file.parent / "kotlin-build-all-formats"
    jar = build_dir / "test_main.jar"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if jar.exists():
            return jar
        if log.exists():
            return None
        names = [(f, unictest_names.generated_name(target_file, f)) for f in formats]
        main_file = build_dir / "test_main.kt"
        main_file.write_text(harness_all(names))
        source = build_dir / "test_target.kt"
        shutil.copyfile(target_file, source)
        cmd = [kotlinc, "-nowarn", "-include-runtime", "-d", jar.as_posix(), main_file.as_posix(), source.as_posix()]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True, env=kotlinc_env())
        if proc.returncode != 0 or not jar.exists():
            log.write_text(proc.stdout + proc.stderr)
            return None
        return jar


# The program of a format is built once for all the inputs of the source: the first test builds
# it, and the others wait for it
def build(kotlinc: str, target_file: pl.Path, format_name: str) -> tuple[pl.Path | None, str]:
    runner_dir = target_file.parent
    build_dir = runner_dir / f"kotlin_build_{format_name}"
    jar = build_dir / "test_main.jar"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if jar.exists():
            return jar, ""
        if log.exists():
            return None, log.read_text()
        main_file = build_dir / "test_main.kt"
        main_file.write_text(harness(unictest_names.generated_name(target_file, format_name)))
        source = build_dir / "test_target.kt"
        shutil.copyfile(target_file, source)
        cmd = [kotlinc, "-nowarn", "-include-runtime", "-d", jar.as_posix(), main_file.as_posix(), source.as_posix()]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True, env=kotlinc_env())
        if proc.returncode != 0 or not jar.exists():
            log.write_text(proc.stdout + proc.stderr)
            return None, proc.stdout + proc.stderr
        return jar, ""


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    kotlinc = find_kotlinc()
    if kotlinc is None:
        unictest_report.fail("compile", "no kotlinc on PATH and KOTLINC is not set", code=1)
        sys.exit(1)

    target_file = pl.Path(TEST_TARGET_FILE).resolve()
    args = [INPUT_FILE, OUTPUT_FILE]
    exe = None
    formats = unictest_compile.candidate_formats(target_file.parent, TEST_TARGET_FORMAT)
    if formats is not None:
        exe = build_all(kotlinc, target_file, formats)
        if exe is not None:
            args.append(TEST_TARGET_FORMAT)
    if exe is None:
        exe, errors = build(kotlinc, target_file, TEST_TARGET_FORMAT)
    if exe is None:
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    print(f"\nRunning: {exe} {' '.join(args)}", flush=True)
    proc = subprocess.run(["java", "-Xss16m", "-jar", exe.as_posix()] + args, capture_output=True, text=True)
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
