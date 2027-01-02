#!/usr/bin/env python3
# Test logic for ebm2lua
import unictest_names
import sys
import os
import subprocess
import json
import shutil

import unictest_report


# The interpreter: lua5.4 or lua on PATH, else the path in the environment variable LUA
def find_lua():
    for name in ("lua5.4", "lua"):
        found = shutil.which(name)
        if found:
            return found
    return os.environ.get("LUA")


HARNESS = r"""
if math.type == nil or string.pack == nil then
    io.stderr:write("Lua 5.3 or later is needed, this is " .. _VERSION .. "\n")
    os.exit(1)
end
local target_path, input_path, output_path, format_name = arg[1], arg[2], arg[3], arg[4]
local module = dofile(target_path)
local format = module[format_name]
if format == nil then
    io.stderr:write("the file has no format " .. format_name .. "\n")
    os.exit(1)
end
local input = assert(io.open(input_path, "rb"))
local data = input:read("a")
input:close()

-- an error of the generated code is a table with its kind (ADR 0074)
local function say(e)
    if type(e) == "table" and e.kind then
        return e.kind .. ": " .. tostring(e)
    end
    return tostring(e)
end

local ok, object = xpcall(format.decode, debug.traceback, data)
if not ok then
    io.stderr:write("Decode error: " .. say(object) .. "\n")
    os.exit(10)
end
local encoded
ok, encoded = xpcall(object.encode, debug.traceback, object)
if not ok then
    io.stderr:write("Encode error: " .. say(encoded) .. "\n")
    os.exit(20)
end
local output = assert(io.open(output_path, "wb"))
output:write(encoded)
output:close()
"""


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    # the name of the format in the code (type_names of the test info: データ is u30c7u30fcu30bf, ADR 0044)
    TEST_TARGET_FORMAT = unictest_names.generated_name(TEST_TARGET_FILE, sys.argv[4])

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")

    lua_bin = find_lua()
    if lua_bin is None:
        unictest_report.fail("run", "no lua5.4 or lua on PATH and LUA is not set", code=1)
        sys.exit(1)

    test_script = "test_harness.lua"
    with open(test_script, "w", encoding="utf-8") as f:
        f.write(HARNESS)

    args = [os.path.abspath(TEST_TARGET_FILE), INPUT_FILE, OUTPUT_FILE, TEST_TARGET_FORMAT]
    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "lua-local",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2lua unictest ({TEST_TARGET_FORMAT})",
                "program": {"lua": lua_bin, "file": os.path.abspath(test_script)},
                "args": args,
            },
            indent=4,
        )
    )

    print(f"\nRunning test harness: {test_script}", flush=True)
    proc = subprocess.run(
        [lua_bin, test_script, *args],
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
        # The harness prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
