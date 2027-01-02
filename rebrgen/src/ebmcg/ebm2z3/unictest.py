#!/usr/bin/env python3
# Test logic for ebm2z3: the module is an ordinary decoder and encoder in Python, so the test of
# ebm2python runs first. Then the same input runs with formulas (--verify of the module): encode has to
# write the same bytes, and z3 has to compute the value of each formula. Without the module z3 (or with
# UNICTEST_Z3_FORMULAS=0) the formulas are not compared, which the log says.
import importlib.util
import os
import pathlib
import subprocess
import sys

import unictest_names
import unictest_report


# each value of the input takes some KB of memory: an input of 50 KB can need more than 8 GB
MAX_BYTES = int(os.environ.get("UNICTEST_Z3_MAX_BYTES", "8192"))


def run_ebm2python_test():
    path = pathlib.Path(__file__).resolve().parent.parent / "ebm2python" / "unictest.py"
    spec = importlib.util.spec_from_file_location("ebm2python_unictest", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    try:
        module.main()
    except SystemExit as e:
        return e.code or 0
    return 0


def main():
    target_file, input_file, output_file, target_format = sys.argv[1:5]
    code = run_ebm2python_test()
    if code != 0:
        sys.exit(code)  # the report is written
    if os.environ.get("UNICTEST_Z3_FORMULAS", "1") == "0":
        print("the run with formulas is skipped: UNICTEST_Z3_FORMULAS=0")
        return
    size = os.path.getsize(input_file)
    if size > MAX_BYTES:
        print(f"the run with formulas is skipped: {size} bytes, and the limit is {MAX_BYTES} (UNICTEST_Z3_MAX_BYTES)")
        return
    name = unictest_names.generated_name(target_file, target_format)
    proc = subprocess.run([sys.executable, target_file, name, "--verify", input_file], capture_output=True, text=True)
    sys.stdout.write(proc.stdout[-4000:])
    sys.stderr.write(proc.stderr)
    if proc.returncode != 0:
        unictest_report.fail("run", "the run with formulas: " + proc.stderr, code=1)
    written = pathlib.Path(output_file).read_bytes().hex()
    lines = proc.stdout.splitlines()
    if written not in lines[-2:]:
        unictest_report.fail("run", "the run with formulas writes other bytes than the plain one", code=1)


if __name__ == "__main__":
    main()
