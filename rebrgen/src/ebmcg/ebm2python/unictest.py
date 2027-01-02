#!/usr/bin/env python3
# Test logic for ebm2python
import unictest_names
import sys
import os
import shutil
import subprocess as sp
import json

import unictest_report


# The accessor check (script/unictest_accessor.py): run as `test_script.py IN OUT --accessor`
# after the decode -> encode check, in a process of its own.
ACCESSOR_MODE = """
def accessor_main():
    import json
    import os
    import unictest_accessor as ua
    def status(s, reason):
        print(ua.RESULT_PREFIX + json.dumps({{"status": s, "reason": reason}}))
    structs = ua.load({info})
    if structs is None:
        return status("skipped", "no accessor list in the test info")
    entry = ua.find_struct(structs, "{format}")
    if entry is None:
        return status("skipped", "no accessor list of {format}")
    with open(sys.argv[1], 'rb') as f:
        data = f.read()
    a = {format}()
    try:
        a.decode(io.BytesIO(data))
        out = io.BytesIO()
        a.encode(out)
    except Exception as e:
        return status("skipped", f"decode -> encode failed: {{type(e).__name__}}")
    expected = out.getvalue()
    r = ua.Result()
    got, encode_error = b"", None
    try:
        b = ua.python_copy(structs, a, entry["id"], r)
        out = io.BytesIO()
        b.encode(out)
        got = out.getvalue()
    except Exception as e:
        encode_error = f"{{type(e).__name__}}: {{e}}"
    print(ua.RESULT_PREFIX + json.dumps(r.to_json() | {{"expected": expected.hex(), "got": got.hex(), "encode_error": encode_error}}))
    calls = ua.find_calls(os.environ["UNICTEST_ORIGINAL_WORK_DIR"], os.environ["UNICTEST_INPUT_NAME"])
    if calls:
        def encode(o):
            out = io.BytesIO()
            o.encode(out)
            return out.getvalue()
        ua.python_run_calls(a, calls, encode)
"""


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    # the name of the format in the code (type_names of the test info: データ is u30c7u30fcu30bf, ADR 0044)
    TEST_TARGET_FORMAT = unictest_names.generated_name(TEST_TARGET_FILE, sys.argv[4])
    TEST_INFO_FILE = os.path.join(os.path.dirname(os.path.abspath(TEST_TARGET_FILE)), "test_info.json")
    # Test logic goes here
    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE}")
    # Make stub python module that
    os.makedirs("ebm_python_module", exist_ok=True)
    with open(f"ebm_python_module/__init__.py", "w") as f:
        f.write(f"from .test_target import {TEST_TARGET_FORMAT}\n")
    # copy test_target to stub module
    with open(TEST_TARGET_FILE, "rb") as f_src:
        with open(
            os.path.join("ebm_python_module", os.path.basename(TEST_TARGET_FILE)), "wb"
        ) as f_dst:
            f_dst.write(f_src.read())
    copy_bytecode_once(TEST_TARGET_FILE)
    print(f"Created stub module in ebm_python_module/")
    # add test script file that uses the module
    with open("test_script.py", "w") as f:
        f.write("#!/usr/bin/env python3\n")
        f.write("import sys\n")
        f.write("import io\n")
        f.write("import traceback\n")
        f.write(f"from ebm_python_module import {TEST_TARGET_FORMAT}\n")
        f.write(ACCESSOR_MODE.format(format=TEST_TARGET_FORMAT, info=json.dumps(TEST_INFO_FILE)))
        f.write("def main():\n")
        f.write("    if '--accessor' in sys.argv:\n")
        f.write("        return accessor_main()\n")
        f.write(f"    print('Running test for {TEST_TARGET_FORMAT}')\n")
        f.write("    with open(sys.argv[1], 'rb') as f:\n")
        f.write("       data = f.read()\n")
        f.write("       data = io.BytesIO(data)\n")
        f.write(f"    target = {TEST_TARGET_FORMAT}()\n")
        f.write("    try:\n")
        f.write("       target.decode(data)\n")
        f.write("    except Exception as e:\n")
        f.write("       print(f'Error during decoding: {e}')\n")
        f.write("       print(traceback.format_exc())\n")
        f.write("       sys.exit(10) # for testing purposes\n")
        f.write("    decoded_data = f'{target}'\n")
        if os.environ["UNICTEST_VERBOSE"] == "0":
            f.write(
                "    decoded_data = decoded_data[0:100] + '...' if len(decoded_data) > 100 else decoded_data\n"
            )
        f.write("    print(f'Decoded data: {decoded_data}')\n")
        f.write("    data = io.BytesIO()\n")
        f.write("    try:\n")
        f.write("       target.encode(data)\n")
        f.write("    except Exception as e:\n")
        f.write("       print(f'Error during encoding: {e}')\n")
        f.write("       print(traceback.format_exc())\n")
        f.write("       sys.exit(20) # for testing purposes\n")
        f.write("    with open(sys.argv[2], 'wb') as f:\n")
        f.write("        f.write(data.getvalue())\n")
        f.write("    print('Test completed successfully.')\n")
        f.write("if __name__ == '__main__':\n")
        f.write("    main()\n")
    # Run the test script
    print(f"\nRunning test script: test_script.py", flush=True)
    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "debugpy",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2python unictest ({TEST_TARGET_FORMAT})",
                "program": os.path.abspath("test_script.py"),
                "args": [
                    INPUT_FILE,
                    OUTPUT_FILE,
                ],
            },
            indent=4,
        )
    )
    proc = sp.run(
        [
            sys.executable,
            "test_script.py",
            INPUT_FILE,
            OUTPUT_FILE,
        ],
        env=os.environ,
        capture_output=True,
        text=True,
    )
    sys.stdout.write(proc.stdout or "")
    sys.stderr.write(proc.stderr or "")
    run_accessor_check(proc.returncode, INPUT_FILE, OUTPUT_FILE)

    if proc.returncode != 0:
        # test_script.py prints a traceback and exits 10 (decode) / 20 (encode);
        # map that to the phase, reason taken from the traceback on stderr.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr or proc.stdout, code=proc.returncode)

    sys.exit(proc.returncode)


def copy_bytecode_once(target_file):
    """Compile the generated module once for all the inputs that share it (unictest_compile),
    and put the .pyc next to this input's copy of the module.

    A module of some MB takes seconds to compile, and each input imports it in two
    processes. The .pyc is of the checked-hash kind: the import compares it with the hash
    of the source, not with the time of the file, so a copy made at any time is used, and
    a .pyc of other source (the generated code changed) is not used but compiled again.
    """
    import pathlib
    import py_compile
    import unictest_compile

    if sys.implementation.cache_tag is None:
        return
    source = pathlib.Path(target_file).resolve()
    pyc_dir = source.parent / f"{source.stem}_python_pyc"
    pyc_name = f"{source.stem}.{sys.implementation.cache_tag}.pyc"

    def compile_module(pyc_dir):
        try:
            py_compile.compile(
                str(source),
                cfile=str(pyc_dir / pyc_name),
                doraise=True,
                invalidation_mode=py_compile.PycInvalidationMode.CHECKED_HASH,
            )
        except py_compile.PyCompileError as e:
            # the import of the test reports the error as before
            return sp.CompletedProcess([], 1, "", str(e))
        return sp.CompletedProcess([], 0, "", "")

    result = unictest_compile.compile_once(pyc_dir, compile_module)
    if result.returncode != 0:
        return
    cache_dir = os.path.join("ebm_python_module", "__pycache__")
    os.makedirs(cache_dir, exist_ok=True)
    shutil.copyfile(pyc_dir / pyc_name, os.path.join(cache_dir, pyc_name))


def run_accessor_check(first_returncode, input_file, output_file):
    """The accessor check, in a second process. Only a call of the input (`calls`) that fails makes the input fail."""
    import time
    import unictest_accessor

    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        return
    if first_returncode != 0:
        print("UNICTEST_ACCESSOR: skipped: the decode -> encode check failed | copied=0 absent=0 skipped=-", flush=True)
        return
    start = time.monotonic()
    proc = sp.run(
        [sys.executable, "test_script.py", input_file, output_file + ".accessor", "--accessor"],
        env=os.environ,
        capture_output=True,
        text=True,
    )
    unictest_accessor.finish_run(proc, unictest_accessor.calls_of_input(), time.monotonic() - start)


if __name__ == "__main__":
    main()
