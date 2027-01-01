#!/usr/bin/env python3
# Test logic for ebm2ruby
import sys
import os
import re
import subprocess
import json
import shutil

import unictest_report


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    ruby_bin = shutil.which("ruby") or "ruby"

    # Use forward slashes for Ruby path compatibility on Windows
    target_path = os.path.abspath(TEST_TARGET_FILE).replace("\\", "/")
    target_path_repr = repr(target_path)

    # the name of a class starts with an uppercase letter: ebm2ruby gives V to all that are not ASCII
    if ord(TEST_TARGET_FORMAT[0]) >= 0x80:
        TEST_TARGET_FORMAT = "V" + TEST_TARGET_FORMAT
    # ebm2ruby adds _ebm to a name of Ruby, such as Integer
    with open(TEST_TARGET_FILE, encoding="utf-8") as f:
        if re.search(rf"^\s*class {TEST_TARGET_FORMAT}_ebm\b", f.read(), re.MULTILINE):
            TEST_TARGET_FORMAT += "_ebm"

    ruby_script = f"""require 'stringio'
load {target_path_repr}

input = StringIO.new(File.binread(ARGV[0]).b)
target = {TEST_TARGET_FORMAT}.new
begin
  target.decode(input)
rescue => e
  $stderr.puts "Decode error: #{{e.class}}: #{{e.message}}"
  $stderr.puts e.backtrace.join("\\n")
  exit 10
end

output = StringIO.new
begin
  target.encode(output)
rescue => e
  $stderr.puts "Encode error: #{{e.class}}: #{{e.message}}"
  $stderr.puts e.backtrace.join("\\n")
  exit 20
end

File.binwrite(ARGV[1], output.string)
"""

    test_script = "test_harness.rb"
    with open(test_script, "w", encoding="utf-8") as f:
        f.write(ruby_script)

    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "ruby_lsp",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2ruby unictest ({TEST_TARGET_FORMAT})",
                "program": os.path.abspath(test_script),
                "args": [INPUT_FILE, OUTPUT_FILE],
            },
            indent=4,
        )
    )

    print(f"\nRunning test harness: {test_script}", flush=True)
    proc = subprocess.run(
        [ruby_bin, test_script, INPUT_FILE, OUTPUT_FILE],
        capture_output=True,
        text=True,
    )

    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)

    if proc.returncode != 0:
        print(f"Test script failed with exit code {proc.returncode}")
        # The Ruby harness prints "Decode error: X" / "Encode error: X" to stderr
        # and exits 10 / 20; map that to the phase, reason is that captured stderr.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
