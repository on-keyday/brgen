#!/usr/bin/env python3
# Test logic for ebm2ocaml
import fcntl
import pathlib as pl
import shutil
import subprocess
import sys

import unictest_compile
import unictest_names
import unictest_report

# The warnings of the compiler are errors, except those that the generated file turns off itself
# and those that are a matter of style (ADR 0077)
OCAML_FLAGS = ["-w", "+a-4-9-40-41-42-44-45-70", "-warn-error", "+a"]


# One program for the formats: the third argument is the place of the format in the list
def harness(modules: list[str]) -> str:
    cases = "".join(
        f"""  | "{i}" -> run (fun data -> Test_target.{module}.decode data) (fun v -> Test_target.{module}.encode v)
"""
        for i, module in enumerate(modules)
    )
    return f"""let run decode encode =
  let input = Sys.argv.(1) and output = Sys.argv.(2) in
  let data = In_channel.with_open_bin input In_channel.input_all in
  match decode data with
  | Error e ->
    prerr_endline ("Decode error: " ^ Test_target.Bgn.to_string e);
    exit 10
  | Ok (v, _) ->
    match encode v with
    | Error e ->
      prerr_endline ("Encode error: " ^ Test_target.Bgn.to_string e);
      exit 20
    | Ok s -> Out_channel.with_open_bin output (fun oc -> Out_channel.output_string oc s)

let () =
  match Sys.argv.(3) with
{cases}  | format ->
    prerr_endline ("no test of the format " ^ format);
    exit 2
"""


def module_name(name: str) -> str:
    return name[:1].upper() + name[1:]


# A program is compiled once for all the inputs that use it: the first test compiles it, and the
# others wait for it.
def build(build_dir: pl.Path, target_file: pl.Path, formats: list[str]) -> tuple[pl.Path | None, str]:
    program = build_dir / "main"
    done = build_dir / "done"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if done.exists():
            return program, ""
        if log.exists():
            return None, log.read_text(encoding="utf-8")
        shutil.copyfile(target_file, build_dir / "test_target.ml")
        modules = [module_name(unictest_names.generated_name(target_file, f)) for f in formats]
        (build_dir / "test_main.ml").write_text(harness(modules), encoding="utf-8")
        cmd = ["ocamlfind", "ocamlopt", *OCAML_FLAGS, "test_target.ml", "test_main.ml", "-o", "main"]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, cwd=build_dir, capture_output=True, text=True, encoding="utf-8", errors="replace")
        # ocamlfind warns about a directory of its configuration that the toolchain does not have
        out = "\n".join(line for line in (proc.stdout + proc.stderr).splitlines() if "stublibs" not in line)
        if proc.returncode != 0:
            log.write_text(out, encoding="utf-8")
            return None, out
        # the objects are not needed any more
        for f in build_dir.glob("*.o"):
            f.unlink()
        for f in build_dir.glob("*.cm[iox]"):
            f.unlink()
        done.touch()
        return program, ""


def main():
    target_file, input_file, output_file, format_name = sys.argv[1:5]
    print(f"Testing {target_file} with {input_file} and {output_file}")

    if not shutil.which("ocamlfind"):
        unictest_report.fail("compile", "no ocamlfind on PATH", code=1)
        sys.exit(1)

    target = pl.Path(target_file).resolve()
    # All the formats of the source in one program. When it does not compile, each format is
    # compiled alone, so that a format that does not compile fails only its own inputs.
    program = None
    formats = unictest_compile.candidate_formats(target.parent, format_name)
    if formats is not None:
        program, _ = build(target.parent / "ocaml_build", target, formats)
    if program is None:
        formats = [format_name]
        program, errors = build(target.parent / f"ocaml_build_{format_name}", target, formats)
    if program is None:
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    cmd = [program.as_posix(), input_file, output_file, str(formats.index(format_name))]
    print(f"\nRunning: {' '.join(cmd)}", flush=True)
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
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
