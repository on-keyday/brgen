#!/usr/bin/env python3
# Test logic for ebm2julia
#
# julia starts in about 0.5 s and compiles what it runs: the generated module and a harness are
# made packages and precompiled once for the format (a pkgimage in a depot of the build
# directory), and each input runs them in about 0.2 s (ADR 0085).
import sys
import os
import re
import subprocess
import shutil
import fcntl
import uuid
import pathlib as pl

import unictest_names
import unictest_report


# julia on PATH, else the path in the environment variable JULIA
def find_julia():
    found = shutil.which("julia")
    if found:
        return found
    return os.environ.get("JULIA")


def harness(module: str, format_name: str) -> str:
    return f"""module BgnHarness

import {module}

function run(input::String, output::String)::Int
    data = read(input)
    local obj
    try
        obj, _ = {module}.decode({module}.{format_name}, data)
    catch e
        e isa {module}.BgnError || rethrow()
        println(stderr, "Decode error: ", e.kind, ": ", e.msg)
        return 10
    end
    local encoded
    try
        encoded = {module}.encode(obj)
    catch e
        e isa {module}.BgnError || rethrow()
        println(stderr, "Encode error: ", e.kind, ": ", e.msg)
        return 20
    end
    write(output, encoded)
    return 0
end

precompile(run, (String, String))

end
"""


# The option sets: default keeps the bounds checks of Julia (a BoundsError is a crash, not 10 nor
# 20), release removes them (--check-bounds=no): the generated code must give the same results
# without them (ADR 0085)
def julia_flags(option_set: str) -> list[str]:
    flags = ["--startup-file=no", "--history-file=no"]
    if option_set == "release":
        flags.append("--check-bounds=no")
    return flags


def package(dir: pl.Path, name: str, source: str, deps: dict[str, str]) -> str:
    """A package of one module in dir/name: its uuid"""
    id = str(uuid.uuid5(uuid.NAMESPACE_URL, "bgn-unictest/" + name))
    (dir / name / "src").mkdir(parents=True, exist_ok=True)
    (dir / name / "src" / f"{name}.jl").write_text(source, encoding="utf-8")
    project = f'name = "{name}"\nuuid = "{id}"\nversion = "0.1.0"\n'
    if deps:
        project += "\n[deps]\n" + "".join(f'{k} = "{v}"\n' for k, v in deps.items())
    (dir / name / "Project.toml").write_text(project, encoding="utf-8")
    return id


def environment(build_dir: pl.Path) -> dict:
    env = dict(os.environ)
    env["JULIA_DEPOT_PATH"] = (build_dir / "depot").as_posix()
    env["JULIA_LOAD_PATH"] = os.pathsep.join([(build_dir / "pkgs").as_posix(), "@stdlib"])
    env["JULIA_PKG_OFFLINE"] = "true"
    return env


# The program of a format is precompiled once for all the inputs of the source: the first test
# makes it, and the others wait for it
def build(julia: str, target_file: pl.Path, format_name: str, option_set: str) -> tuple[pl.Path | None, str]:
    runner_dir = target_file.parent
    build_dir = runner_dir / f"jl_build_{option_set}_{format_name}"
    main_file = build_dir / "main.jl"
    done = build_dir / "done"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if done.exists():
            return main_file, ""
        if log.exists():
            return None, log.read_text()
        source = target_file.read_text(encoding="utf-8")
        m = re.search(r"^module (\w+)", source, re.M)
        if not m:
            log.write_text("no module in the generated file")
            return None, log.read_text()
        module = m.group(1)
        pkgs = build_dir / "pkgs"
        module_id = package(pkgs, module, source, {})
        package(pkgs, "BgnHarness", harness(module, unictest_names.generated_name(target_file, format_name)), {module: module_id})
        main_file.write_text("using BgnHarness\nexit(BgnHarness.run(ARGS[1], ARGS[2]))\n", encoding="utf-8")
        cmd = [julia, *julia_flags(option_set), "-e", "using BgnHarness"]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True, env=environment(build_dir))
        if proc.returncode != 0:
            log.write_text(proc.stdout + proc.stderr)
            return None, proc.stdout + proc.stderr
        done.write_text("")
        return main_file, ""


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]
    OPTION_SET_NAME = sys.argv[5] if len(sys.argv) > 5 else "default"

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    julia = find_julia()
    if julia is None:
        unictest_report.fail("compile", "no julia on PATH and JULIA is not set", code=1)
        sys.exit(1)

    target = pl.Path(TEST_TARGET_FILE).resolve()
    main_file, errors = build(julia, target, TEST_TARGET_FORMAT, OPTION_SET_NAME)
    if main_file is None:
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    cmd = [julia, *julia_flags(OPTION_SET_NAME), main_file.as_posix(), INPUT_FILE, OUTPUT_FILE]
    print(f"\nRunning: {' '.join(cmd)}", flush=True)
    proc = subprocess.run(cmd, capture_output=True, text=True, env=environment(main_file.parent))
    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)
    if proc.returncode != 0:
        print(f"Test program failed with exit code {proc.returncode}")
        # The program prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20.
        # An exception of Julia (a BoundsError, a MethodError) is a crash: not 10 nor 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
