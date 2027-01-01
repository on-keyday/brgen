#!/usr/bin/env python3
# Test logic for ebm2elixir
import fcntl
import os
import pathlib as pl
import shutil
import subprocess
import sys

import unictest_names
import unictest_report

# one scheduler: the tests run side by side
ENV = {**os.environ, "ERL_FLAGS": "+S 1:1 +SDio 1 +A 1"}


# The harness takes the module of the format as its first argument: one harness for all the formats
HARNESS = """defmodule TestMain do
  def main([format, input, output]) do
    module = String.to_atom("Elixir." <> format)

    value =
      case module.decode(File.read!(input)) do
        {:ok, value, _rest} -> value
        {:error, e} -> stop(10, "Decode error: #{e.kind}: #{e.message}")
      end

    case module.encode(value) do
      {:ok, data} -> File.write!(output, data)
      {:error, e} -> stop(20, "Encode error: #{e.kind}: #{e.message}")
    end
  end

  defp stop(code, message) do
    IO.puts(:stderr, message)
    System.halt(code)
  end
end
"""


# The modules of a source are compiled once for all its formats and inputs: the first test
# compiles them, and the others wait for it. A warning of the compiler is an error.
def build(target_file: pl.Path) -> tuple[pl.Path | None, str]:
    build_dir = target_file.parent / "elixir_build"
    beams = build_dir / "ebin"
    done = build_dir / "done"
    log = build_dir / "build.log"
    build_dir.mkdir(exist_ok=True)
    with open(build_dir / "lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if done.exists():
            return beams, ""
        if log.exists():
            return None, log.read_text(encoding="utf-8")
        beams.mkdir(exist_ok=True)
        main_file = build_dir / "test_main.ex"
        main_file.write_text(HARNESS, encoding="utf-8")
        cmd = ["elixirc", "--warnings-as-errors", "-o", beams.as_posix(), target_file.as_posix(), main_file.as_posix()]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", env=ENV)
        if proc.returncode != 0:
            log.write_text(proc.stdout + proc.stderr, encoding="utf-8")
            return None, proc.stdout + proc.stderr
        done.touch()
        return beams, ""


def main():
    target_file, input_file, output_file, format_name = sys.argv[1:5]
    print(f"Testing {target_file} with {input_file} and {output_file}")

    if not shutil.which("elixirc"):
        unictest_report.fail("compile", "no elixirc on PATH", code=1)
        sys.exit(1)

    target = pl.Path(target_file).resolve()
    beams, errors = build(target)
    if beams is None:
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    module = unictest_names.generated_name(target, format_name)
    cmd = ["elixir", "-pa", beams.as_posix(), "-e", "TestMain.main(System.argv())", module, input_file, output_file]
    print(f"\nRunning: {' '.join(cmd)}", flush=True)
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", env=ENV)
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
