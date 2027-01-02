import os
import sys
import pathlib as pl
import subprocess as sp
import json
import difflib

import unictest_report

mode = sys.argv[1]
target_command = sys.argv[2]
preferred_file_ext = sys.argv[3] if len(sys.argv) > 3 else None

env = os.environ.copy()

unictest_env_vars = {k: v for k, v in env.items() if k.startswith("UNICTEST_")}

fuzz_mode = unictest_env_vars.get("UNICTEST_FUZZ_MODE", "0") == "1"
fuzz_seed = unictest_env_vars.get("UNICTEST_FUZZ_SEED", "0")

for e in list(unictest_env_vars.keys()):
    print(f"{e}={unictest_env_vars[e]}")

runner_dir = unictest_env_vars["UNICTEST_RUNNER_DIR"]
original_workdir = unictest_env_vars["UNICTEST_ORIGINAL_WORK_DIR"]
# nast のバックエンド (nast2<lang>) は .bgn を直に読む。ebmgen を通さず、
# nast のビルドディレクトリにある実行ファイルを使う。テスト側は同じ言語の
# ebm2<lang> のハーネス (unictest.py) をそのまま使う — 同じ API を出す前提。
NAST_PREFIX = "nast2"
is_nast = target_command.startswith(NAST_PREFIX)
if is_nast:
    nast_bin_dir = os.environ.get(
        "NAST_BIN_DIR",
        (pl.Path(original_workdir) / "../src/core/nast/build/fast/bin").as_posix(),
    )
    ebm2target = (pl.Path(nast_bin_dir) / target_command).as_posix()
else:
    ebm2target = (pl.Path(original_workdir) / f"tool/{target_command}").as_posix()
if os.name == "nt":
    ebm2target += ".exe"


ebm2target_spec = json.loads(sp.check_output([ebm2target, "--show-flags"]).decode())
file_exts = ebm2target_spec.get("file_extensions", [])
if preferred_file_ext is None:
    if len(file_exts) > 0:
        file_ext = file_exts[0]
    else:
        print(f"No file extensions specified by target command: {target_command}")
else:
    file_ext = preferred_file_ext


setup_target_file = pl.Path(runner_dir) / f"test_target{file_ext}"

# Resolve which source directory the tool lives in (ebmcg = compiled generator, ebmip = interpreter)
def find_tool_unictest_script(workdir: pl.Path, command: str) -> pl.Path:
    if command.startswith(NAST_PREFIX):
        command = "ebm2" + command[len(NAST_PREFIX):]
    for subdir in ("ebmcg", "ebmip"):
        candidate = workdir / "src" / subdir / command / "unictest.py"
        if candidate.exists():
            return candidate
    raise FileNotFoundError(f"unictest.py not found for {command} in src/ebmcg or src/ebmip")

def is_interpreter_tool(workdir: pl.Path, command: str) -> bool:
    return (workdir / "src" / "ebmip" / command / "unictest.py").exists()


def hexdump(data: bytes) -> str:
    result = ""
    for i in range(0, len(data), 16):
        chunk = data[i : i + 16]
        hex_bytes = " ".join(f"{b:02x}" for b in chunk)
        ascii_bytes = "".join((chr(b) if 32 <= b < 127 else ".") for b in chunk)
        result += f"{i:08x}  {hex_bytes:<48}  |{ascii_bytes}|\n"
    return result


# setup_options prefixed with "ebmgen:" are routed to ebmgen instead of the
# ebm2<lang> generator (e.g. "ebmgen:--very-slow-bit-ops").
EBMGEN_OPTION_PREFIX = "ebmgen:"
VSLOW_EBMGEN_OPTION = EBMGEN_OPTION_PREFIX + "--very-slow-bit-ops"
VSLOW_FALLBACK_MARKER = "vslow_fallback.txt"


def split_setup_options() -> tuple[list, list]:
    options = [
        o
        for o in unictest_env_vars["UNICTEST_OPTION_SET_SETUP_OPTIONS"].split(",")
        if o
    ]
    ebmgen_args = [
        o[len(EBMGEN_OPTION_PREFIX):] for o in options if o.startswith(EBMGEN_OPTION_PREFIX)
    ]
    target_args = [o for o in options if not o.startswith(EBMGEN_OPTION_PREFIX)]
    return ebmgen_args, target_args


def is_vslow_option_set() -> bool:
    return VSLOW_EBMGEN_OPTION in unictest_env_vars[
        "UNICTEST_OPTION_SET_SETUP_OPTIONS"
    ].split(",")


def shift_bits(data: bytes, k: int) -> bytes:
    # prefix k zero bits (msb-first stream), pad the tail byte with zeros
    total = k + len(data) * 8
    out = bytearray((total + 7) // 8)
    for i in range(len(data) * 8):
        bit = (data[i // 8] >> (7 - (i % 8))) & 1
        p = k + i
        out[p // 8] |= bit << (7 - (p % 8))
    return bytes(out)


if mode == "setup" and is_nast:
    _, additional_args = split_setup_options()
    cmd = [ebm2target, "-i", unictest_env_vars["UNICTEST_SOURCE_FILE"]] + additional_args
    print(f"\nRunning command: {' '.join(cmd)}")
    result = sp.run(cmd, timeout=60, capture_output=True)
    if result.stderr:
        sys.stderr.write(result.stderr.decode("utf-8", errors="replace"))
    if result.returncode != 0:
        sys.exit(result.returncode)
    with open(setup_target_file, "wb") as f:
        f.write(result.stdout)
    # the backend writes no test_info.json: the harness finds the name of a format in the code
    # from this one (unictest_names.generated_name), as for the ebm2<lang> generators
    sys.path.insert(0, str(pl.Path(__file__).parent))
    import unictest_names

    formats = [f for f in unictest_env_vars.get("UNICTEST_CANDIDATE_FORMATS", "").split(",") if f]
    formats.append(unictest_env_vars.get("UNICTEST_INPUT_FORMAT", ""))
    type_names = unictest_names.names_in_code(result.stdout.decode("utf-8", errors="replace"), [f for f in formats if f])
    (pl.Path(runner_dir) / "test_info.json").write_text(json.dumps({"type_names": type_names}, ensure_ascii=False), encoding="utf-8")

elif mode == "setup":
    # The formats of this source that the inputs test: a runner may compile the generated code
    # once for all of them (see candidate_formats in unictest_compile.py)
    candidate_formats = [f for f in unictest_env_vars.get("UNICTEST_CANDIDATE_FORMATS", "").split(",") if f]
    with open(pl.Path(runner_dir) / "candidate_formats.json", "w", encoding="utf-8") as f:
        json.dump(candidate_formats, f)

    ebmgen = (pl.Path(original_workdir) / "tool/ebmgen").as_posix()
    if os.name == "nt":
        ebmgen += ".exe"
    ebm_input_file = (pl.Path(runner_dir) / "runner_input.ebm").as_posix()

    ebmgen_args, additional_args = split_setup_options()

    cmd = [
        ebmgen,
        "-i",
        unictest_env_vars["UNICTEST_SOURCE_FILE"],
        "-o",
        ebm_input_file,
    ] + ebmgen_args
    print(f"\nRunning command: {' '.join(cmd)}")
    ebmgen_result = sp.run(cmd, timeout=60, capture_output=True, text=True)
    if ebmgen_result.stdout:
        print(ebmgen_result.stdout, end="")
    if ebmgen_result.stderr:
        sys.stderr.write(ebmgen_result.stderr)
    if ebmgen_result.returncode != 0:
        sys.exit(ebmgen_result.returncode)

    # very_slow_bit_ops: terminals kept in byte-IO form are only correct at
    # byte-aligned bit offsets; record a marker so the test phase downgrades
    # shifted comparisons to the offset-0 differential only.
    marker = pl.Path(runner_dir) / VSLOW_FALLBACK_MARKER
    fallback_lines = [
        line
        for line in (ebmgen_result.stderr or "").splitlines()
        if "very_slow_bit_ops" in line and "kept byte-IO form" in line
    ]
    if fallback_lines:
        marker.write_text("\n".join(fallback_lines) + "\n")
    elif marker.exists():
        marker.unlink()

    if is_interpreter_tool(pl.Path(original_workdir), target_command):
        # Interpreter tools (ebmip) don't generate source code.
        # Write the EBM file path so unictest.py can locate it.
        with open(setup_target_file, "w") as f:
            f.write(ebm_input_file)
        print(f"Interpreter tool setup: EBM path written to {setup_target_file}")
    else:
        test_info_file = pl.Path(runner_dir) / "test_info.json"
        cmd = [
            ebm2target,
            "-i",
            ebm_input_file,
            "--debug-unimplemented",
            "--test-info",
            test_info_file.as_posix(),
        ]
        cmd.extend(additional_args)
        print(f"\nRunning command: {' '.join(cmd)}")
        output = sp.check_output(cmd, timeout=60)

        with open(setup_target_file, "wb") as f:
            f.write(output)

elif mode == "test":
    task_dir = unictest_env_vars["UNICTEST_WORK_DIR"]
    test_format_name = unictest_env_vars["UNICTEST_INPUT_FORMAT"]

    if fuzz_mode:
        # In fuzz mode, generate a random binary input via ebm2rmw
        ebm2rmw = (pl.Path(original_workdir) / "tool/ebm2rmw").as_posix()
        if os.name == "nt":
            ebm2rmw += ".exe"
        ebm_input_file = (pl.Path(runner_dir) / "runner_input.ebm").as_posix()
        fuzz_binary_file = (pl.Path(task_dir) / "fuzz_input.bin").as_posix()
        cmd = [
            ebm2rmw,
            "-i", ebm_input_file,
            "--fuzz-generate",
            "--fuzz-seed", fuzz_seed,
            "--fuzz-count", "1",
            "--entry-point", test_format_name,
            "--output-file", fuzz_binary_file,
        ]
        print(f"\nRunning fuzz generator: {' '.join(cmd)}")
        fuzz_gen_result = sp.run(cmd, timeout=60, capture_output=True)
        # Print stderr from ebm2rmw (contains seed info, warnings)
        if fuzz_gen_result.stderr:
            sys.stderr.buffer.write(fuzz_gen_result.stderr)
        if not pl.Path(fuzz_binary_file).exists():
            # Fuzz generator couldn't produce a valid input for this format/seed
            # This is acceptable - exit with decoder failure code
            print(f"Fuzz generator produced no output (format may be too constrained for seed {fuzz_seed})")
            sys.exit(10)
        with open(fuzz_binary_file, "rb") as f:
            input_data = f.read()
        print(f"Fuzz binary generated: {fuzz_binary_file} ({len(input_data)} bytes)")
    else:
        original_input_file = unictest_env_vars["UNICTEST_BINARY_FILE"]
        with open(original_input_file, "rb") as f:
            input_data = f.read()

    input_file = pl.Path(task_dir) / "input.bin"
    with open(input_file, "wb") as f:
        f.write(input_data)
    output_file = pl.Path(task_dir) / "output.bin"
    test_script_file = find_tool_unictest_script(pl.Path(original_workdir), target_command)
    print(f"\nRunning test script: {test_script_file.as_posix()}", flush=True)
    additional_args = unictest_env_vars["UNICTEST_OPTION_SET_RUN_OPTIONS"].split(",")
    optionset_name = unictest_env_vars["UNICTEST_OPTION_SET_NAME"]

    vslow_mode = is_vslow_option_set() and not fuzz_mode
    vslow_offset0_only = False
    if vslow_mode:
        marker = pl.Path(runner_dir) / VSLOW_FALLBACK_MARKER
        if marker.exists():
            vslow_offset0_only = True
            print(
                "very_slow_bit_ops: byte-IO fallback terminals present; "
                "shifted checks are downgraded to the offset-0 differential:"
            )
            print(marker.read_text(), end="")
        else:
            for k in range(1, 8):
                shifted_file = pl.Path(task_dir) / f"shifted_input_{k}.bin"
                with open(shifted_file, "wb") as f:
                    f.write(shift_bits(input_data, k))

    cmds = [
        sys.executable,
        test_script_file.as_posix(),
        setup_target_file.as_posix(),
        input_file.as_posix(),
        output_file.as_posix(),
        test_format_name,
        optionset_name,
    ]
    cmds.extend(additional_args)
    if vslow_offset0_only:
        cmds.append("--vslow-offset0-only")
    # Put script/ on the child's PYTHONPATH so its `import unictest_report`
    # resolves - the test script is spawned from its own runner dir, which is
    # not otherwise on sys.path.
    child_env = os.environ.copy()
    script_dir = pl.Path(__file__).parent.resolve()
    child_env["PYTHONPATH"] = (
        str(script_dir) + os.pathsep + child_env.get("PYTHONPATH", "")
    )
    try:
        sp.check_call(
            cmds,
            stdout=sys.stdout,
            stderr=sys.stderr,
            env=child_env,
        )
    except sp.CalledProcessError as e:
        # The test script has already emitted its own UNICTEST_ERROR: line for
        # the specific compile/run failure; just propagate its exit code.
        print(f"Test script failed with return code: {e.returncode}")
        sys.exit(e.returncode)

    if fuzz_mode:
        # In fuzz mode, skip output comparison - the exit code from the
        # test script is what matters (unictest binary handles judgment)
        if output_file.exists():
            print("Fuzz test completed, output file created.")
        else:
            print("Fuzz test completed, no output file (decode may have failed).")
    else:
        if not output_file.exists():
            unictest_report.report("run", "decoder produced no output file")
            print(f"Output file not created: {output_file.as_posix()}")
            sys.exit(1)
        with open(output_file, "rb") as f:
            output_data = f.read()
        # do compare and binary diff if not match
        if output_data != input_data:
            first_diff = next(
                (i for i, (x, y) in enumerate(zip(input_data, output_data)) if x != y),
                min(len(input_data), len(output_data)),
            )
            unictest_report.report(
                "compare",
                "output mismatch (in {}B vs out {}B, first diff @ 0x{:x})".format(
                    len(input_data), len(output_data), first_diff
                ),
            )
            print("Output data does not match input data!")
            a = hexdump(input_data)
            b = hexdump(output_data)
            print("Hex dump of input data:")
            print(a)
            print("Hex dump of output data:")
            print(b)
            print("Diff between input and output data:")
            diff = difflib.unified_diff(
                a.splitlines(keepends=True),
                b.splitlines(keepends=True),
                fromfile="input_data",
                tofile="output_data",
            )
            for line in diff:
                print(line, end="")
            sys.exit(1)
        else:
            print("Output data matches input data.")
        if vslow_mode:
            if vslow_offset0_only:
                print(
                    "very_slow_bit_ops: shifted comparisons skipped "
                    "(byte-IO fallback terminals); offset-0 differential was verified in-harness"
                )
            else:
                # bit-exactness oracle: the harness re-encoded each shifted input at
                # bit offset k; outputs must match the python-shifted reference
                for k in range(1, 8):
                    exp_file = pl.Path(task_dir) / f"shifted_input_{k}.bin"
                    got_file = pl.Path(task_dir) / f"output_shifted_{k}.bin"
                    if not got_file.exists():
                        unictest_report.report(
                            "vslow-shifted", f"harness did not produce output_shifted_{k}.bin"
                        )
                        sys.exit(1)
                    with open(exp_file, "rb") as f:
                        exp_data = f.read()
                    with open(got_file, "rb") as f:
                        got_data = f.read()
                    if got_data != exp_data:
                        first_diff = next(
                            (
                                i
                                for i, (x, y) in enumerate(zip(exp_data, got_data))
                                if x != y
                            ),
                            min(len(exp_data), len(got_data)),
                        )
                        unictest_report.report(
                            "vslow-shifted",
                            "k={} shifted encode mismatch (exp {}B vs got {}B, first diff @ 0x{:x})".format(
                                k, len(exp_data), len(got_data), first_diff
                            ),
                        )
                        print("Hex dump of expected (python-shifted input):")
                        print(hexdump(exp_data))
                        print("Hex dump of harness output:")
                        print(hexdump(got_data))
                        sys.exit(1)
                print("very_slow_bit_ops: shifted encode outputs match reference (k=1..7)")
else:
    print(f"Unknown mode: {mode}")
    sys.exit(1)
