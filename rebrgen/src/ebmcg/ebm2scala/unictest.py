#!/usr/bin/env python3
# Test logic for ebm2scala: compile the generated module with scala-cli and
# run a decode -> re-encode round trip against the input file.
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys

import unictest_compile
import unictest_names
import unictest_report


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



# The kind of an error is not in its text: it is printed in front
KIND = """  def kind(e: Throwable): String = e match {
    case b: BgnGenerated.BgnError => s"${b.kind}: "
    case _ => ""
  }
"""


# The main of the test program of a format, as the body of a method
def driver_body(format_class: str) -> str:
    return f"""    val input = java.nio.file.Files.readAllBytes(java.nio.file.Paths.get(args(0)));
    val obj = new BgnGenerated.{format_class}();
    try {{
      obj.decode(new BgnGenerated.BgnInput(input));
    }} catch {{
      case e: Throwable => {{
        System.err.println("Decode error: " + kind(e) + e);
        e.printStackTrace();
        sys.exit(10);
      }}
    }}
    val out = new BgnGenerated.BgnOutput();
    try {{
      obj.encode(out);
    }} catch {{
      case e: Throwable => {{
        System.err.println("Encode error: " + kind(e) + e);
        e.printStackTrace();
        sys.exit(20);
      }}
    }}
    java.nio.file.Files.write(java.nio.file.Paths.get(args(1)), out.toBytes());
    println("Round-trip succeeded, wrote " + out.offset + " bytes");
"""


def driver(format_class: str) -> str:
    return "object Main {\n" + KIND + "  def main(args: Array[String]): Unit = {\n" + driver_body(format_class) + "  }\n}\n"


# One test program for all the formats of the source: the third argument names the format
def driver_all(names: list[tuple[str, str]]) -> str:
    code = "object Main {\n" + KIND
    for i, (_, format_class) in enumerate(names):
        code += f"  def bgnTest{i}(args: Array[String]): Unit = {{\n" + driver_body(format_class) + "  }\n"
    code += "  def main(args: Array[String]): Unit = {\n    args(2) match {\n"
    for i, (format_name, _) in enumerate(names):
        code += f'      case "{format_name}" => bgnTest{i}(args)\n'
    code += '      case other => {\n        System.err.println("no test of the format " + other);\n        sys.exit(2);\n      }\n'
    code += "    }\n  }\n}\n"
    return code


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
    # (the name in the code may differ from the one of the .bgn: Int_ for Int)
    format_class = unictest_names.generated_name(TEST_TARGET_FILE, TEST_TARGET_FORMAT).replace(".", "_")

    target = pl.Path(TEST_TARGET_FILE).resolve()

    # --server=false: no Bloop daemon, so parallel unictest batches don't
    # contend on a shared compile server. It is a sub-command option, so it
    # goes after compile/run, not before.
    common = [scala_cli, "--power"]
    run_args = ["run", "--server=false", ".", "--main-class", "Main"]
    # `run --command` compiles once and prints the java command line it would
    # run, one argument per line, instead of running it. Each start of
    # scala-cli costs seconds, so the driver is run with that command directly,
    # by the same java that scala-cli chose.
    def compiler(driver_src: str):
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

        return compile_project

    # One project for all the formats of the source, compiled once for all its inputs. If it does
    # not compile, each format has its own project as before, so that a format that does not
    # compile fails only its own inputs.
    result = None
    run_format = []
    formats = unictest_compile.candidate_formats(target.parent, TEST_TARGET_FORMAT)
    if formats is not None:
        names = [(f, unictest_names.generated_name(TEST_TARGET_FILE, f).replace(".", "_")) for f in formats]
        proj_dir = target.parent / f"{target.stem}-all-formats-scala-proj"
        result = unictest_compile.compile_once(proj_dir, compiler(driver_all(names)))
        if result.returncode == 0:
            run_format = [TEST_TARGET_FORMAT]
        else:
            result = None
    if result is None:
        proj_dir = target.parent / f"{target.stem}_{format_class}_scala_proj"
        result = unictest_compile.compile_once(proj_dir, compiler(driver(format_class)))

    print(
        f"Testing ebm2scala ({OPTION_SET_NAME}): format={format_class}, "
        f"project={proj_dir.name}",
        flush=True,
    )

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
    cmd += files + run_format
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
