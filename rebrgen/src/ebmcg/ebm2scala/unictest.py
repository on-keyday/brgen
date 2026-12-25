#!/usr/bin/env python3
# Test logic for ebm2scala: compile the generated module with scala-cli and
# run a decode -> re-encode round trip against the input file.
import json
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import time

import unictest_report

# All the compiles of a run may be queued before the one that is waited for.
COMPILE_WAIT_SECONDS = 1500


def find_scala_cli() -> str:
    # SCALA_CLI env var wins; otherwise PATH lookup.
    env = os.environ.get("SCALA_CLI")
    if env:
        return env
    found = shutil.which("scala-cli")
    if found:
        return found
    unictest_report.fail("harness", "scala-cli not found (install it or set SCALA_CLI)")
    raise AssertionError("unreachable")


def compile_once(proj_dir: pl.Path, compile_fn) -> sp.CompletedProcess:
    """Compile the project in proj_dir, or take the result of the test that did.

    Many inputs share a generated file and a format, and each start of
    scala-cli costs seconds. The test that creates the directory compiles and
    leaves its result there; the others wait for it.
    """
    result_path = proj_dir / "compile_result.json"
    try:
        os.mkdir(proj_dir)
        owner = True
    except FileExistsError:
        owner = False
    if owner:
        result = compile_fn(proj_dir)
        tmp_path = proj_dir / "compile_result.json.tmp"
        with open(tmp_path, "w", encoding="utf-8") as f:
            json.dump([result.returncode, result.stdout, result.stderr], f)
        os.replace(tmp_path, result_path)
        return result
    deadline = time.monotonic() + COMPILE_WAIT_SECONDS
    while not result_path.exists():
        if time.monotonic() > deadline:
            unictest_report.fail(
                "harness",
                f"no compile result in {proj_dir} after {COMPILE_WAIT_SECONDS}s (the test that compiles it was stopped?)",
            )
        time.sleep(0.2)
    with open(result_path, encoding="utf-8") as f:
        code, out, err = json.load(f)
    return sp.CompletedProcess([], code, out, err)


def main():
    TEST_TARGET_FILE = sys.argv[1]  # The generated .scala file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]  # The format (class) name
    OPTION_SET_NAME = sys.argv[5]
    ADDITIONAL_ARGS = sys.argv[6:] if len(sys.argv) > 6 else []

    scala_cli = find_scala_cli()

    # Formats are flat classes in the BgnGenerated object; nested layer paths
    # are "_"-joined by the generator.
    format_class = TEST_TARGET_FORMAT.replace(".", "_")

    driver_src = f"""object Main {{
  def main(args: Array[String]): Unit = {{
    val input = java.nio.file.Files.readAllBytes(java.nio.file.Paths.get(args(0)));
    val obj = new BgnGenerated.{format_class}();
    try {{
      obj.decode(new BgnGenerated.BgnInput(input));
    }} catch {{
      case e: Throwable => {{
        System.err.println("Decode error: " + e);
        e.printStackTrace();
        sys.exit(10);
      }}
    }}
    val out = new BgnGenerated.BgnOutput();
    try {{
      obj.encode(out);
    }} catch {{
      case e: Throwable => {{
        System.err.println("Encode error: " + e);
        e.printStackTrace();
        sys.exit(20);
      }}
    }}
    java.nio.file.Files.write(java.nio.file.Paths.get(args(1)), out.toBytes());
    println("Round-trip succeeded, wrote " + out.offset + " bytes");
  }}
}}
"""
    target = pl.Path(TEST_TARGET_FILE).resolve()
    proj_dir = target.parent / f"{target.stem}_{format_class}_scala_proj"

    print(
        f"Testing ebm2scala ({OPTION_SET_NAME}): format={format_class}, "
        f"project={proj_dir.name}",
        flush=True,
    )

    # --server=false: no Bloop daemon, so parallel unictest batches don't
    # contend on a shared compile server. It is a sub-command option, so it
    # goes after compile/run, not before.
    common = [scala_cli, "--power"]
    run_args = ["run", "--server=false", ".", "--main-class", "Main"]
    # `run --command` compiles once and prints the java command line it would
    # run, one argument per line, instead of running it. Each start of
    # scala-cli costs seconds, so the driver is run with that command directly,
    # by the same java that scala-cli chose.
    def compile_project(proj_dir: pl.Path) -> sp.CompletedProcess:
        shutil.copyfile(target, proj_dir / "BgnGenerated.scala")
        with open(proj_dir / "Main.scala", "w", encoding="utf-8") as f:
            f.write(driver_src)
        return sp.run(
            common + run_args + ["--command", "--"],
            cwd=proj_dir,
            capture_output=True,
            text=True,
        )

    result = compile_once(proj_dir, compile_project)
    if result.returncode != 0:
        print("scala-cli compilation failed!")
        print(result.stdout)
        print(result.stderr)
        unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""))

    print("Compilation successful.")

    files = [os.path.abspath(INPUT_FILE), os.path.abspath(OUTPUT_FILE)]
    cmd = [line for line in (result.stdout or "").splitlines() if line]
    if not cmd or not (os.path.isfile(cmd[0]) and os.access(cmd[0], os.X_OK)):
        # no usable java in the printed command: let scala-cli run it
        cmd = common + run_args + ["--"]
    cmd += files
    print(f"Running: {' '.join(cmd)}", flush=True)

    try:
        # A miscompiled decoder can spin forever; don't wedge the whole batch.
        proc = sp.run(cmd, cwd=proj_dir, capture_output=True, text=True, timeout=120)
    except sp.TimeoutExpired as e:
        stdout = e.stdout
        if isinstance(stdout, bytes):
            stdout = stdout.decode(errors="replace")
        sys.stdout.write(stdout or "")
        unictest_report.fail("run", "driver timed out after 120s (likely infinite decode loop)", code=1)
    sys.stdout.write(proc.stdout or "")
    sys.stderr.write(proc.stderr or "")
    if proc.returncode != 0:
        # The driver exits 10 on decode error, 20 on encode error (stderr
        # carries "Decode error: ..." etc.); anything else is 'run'.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr or proc.stdout, code=proc.returncode)


if __name__ == "__main__":
    main()
