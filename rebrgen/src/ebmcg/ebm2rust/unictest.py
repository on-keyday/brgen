#!/usr/bin/env python3
# Test logic for ebm2rust
import sys
import os
import re
import shutil
import subprocess
import pathlib
import json

import unictest_accessor
import unictest_compile
import unictest_names
import unictest_report


# tokio with the features that the async code needs. It is built once for a run (build_tokio):
# built for each format, it took most of the time of the async option sets.
TOKIO_DEPENDENCY = 'tokio = { version = "1", default-features = false, features = ["rt", "macros", "io-util"] }\n'
# the flags that cargo gives rustc for a crate of this project (the dev profile)
RUSTC_FLAGS = ["--crate-name", "test_runner", "--edition=2021", "-C", "embed-bitcode=no", "-C", "debuginfo=2"]


def build_tokio(deps_dir: pathlib.Path):
    """Build tokio in deps_dir once; give the arguments of rustc that link it, or the failed build."""

    def compile_deps(deps_dir: pathlib.Path) -> subprocess.CompletedProcess:
        (deps_dir / "src").mkdir()
        (deps_dir / "src" / "lib.rs").write_text("", encoding="utf-8")
        (deps_dir / "Cargo.toml").write_text(
            '[package]\nname = "tokio_deps"\nversion = "0.1.0"\nedition = "2021"\n\n[dependencies]\n' + TOKIO_DEPENDENCY,
            encoding="utf-8",
        )
        # the messages for a reader go to stderr, the artifacts as JSON to stdout
        result = subprocess.run(
            ["cargo", "build", "--color=never", "--message-format=json-render-diagnostics"],
            cwd=deps_dir,
            capture_output=True,
            text=True,
            env={**os.environ, "CARGO_INCREMENTAL": "0"},
        )
        rlib = None
        # cargo says where each crate is: the directory is not the same in every environment
        dirs = []
        for line in (result.stdout or "").splitlines():
            if not line.startswith("{"):
                continue
            message = json.loads(line)
            if message.get("reason") != "compiler-artifact":
                continue
            dirs += [str(pathlib.Path(f).parent) for f in message["filenames"]]
            if message["target"]["name"] == "tokio":
                rlib = next((f for f in message["filenames"] if f.endswith(".rlib")), None)
        if result.returncode != 0:
            return result
        if rlib is None:
            return subprocess.CompletedProcess(result.args, 1, "", "no rlib of tokio in the output of cargo\n" + (result.stderr or ""))
        link = [arg for d in dict.fromkeys(dirs) for arg in ("-L", f"dependency={d}")] + ["--extern", f"tokio={rlib}"]
        # every format of the run would fail in the same way: try the arguments here, and show the artifacts
        (deps_dir / "probe.rs").write_text("pub use tokio::io::AsyncReadExt;\n", encoding="utf-8")
        probe = subprocess.run(
            ["rustc", "--edition=2021", "--crate-type", "lib", "--emit=metadata", "--out-dir", "target", "probe.rs", *link],
            cwd=deps_dir, capture_output=True, text=True,
        )
        if probe.returncode != 0:
            return subprocess.CompletedProcess(
                probe.args, 1, "", f"tokio was built but cannot be linked\n{probe.stderr}\nrustc {link}\n{result.stdout}"
            )
        return subprocess.CompletedProcess(result.args, 0, json.dumps(link), "")

    result = unictest_compile.compile_once(deps_dir, compile_deps)
    if result.returncode != 0:
        return result
    return json.loads(result.stdout)


CARGO_TOML = """[package]
name = "test_runner"
version = "0.1.0"
edition = "2021"

[dependencies]
"""


def is_async_set(option_set: str) -> bool:
    return option_set in ("async", "async-zero-copy")


# The test of a format: the statements of a main whose `args` are those of the program of the
# format alone (input, output). accessor_call: the name of the dispatcher of the calls in the
# module accessor_check, None when the program has no accessor check of the format.
def test_body(type_name: str, option_set: str, accessor_id, accessor_call) -> str:
    is_async = is_async_set(option_set)
    await_kw = ".await" if is_async else ""
    # For zero-copy option-set: use decode_direct(&data, &mut offset) against the raw slice.
    # For std-io option-set: use conventional Cursor+decode.
    if option_set == "zero-copy":
        decode_block = f"""    let mut target = test_runner::{type_name}::default();
    let mut __offset: usize = 0;
    if let Err(e) = target.decode_direct(&input_data, &mut __offset) {{
        eprintln!("Decode error: {{:?}}", e);
        std::process::exit(10);
    }}"""
    else:
        decode_block = f"""    let mut reader = Cursor::new(&input_data);
    let mut target = test_runner::{type_name}::default();
    if let Err(e) = target.decode(&mut reader){await_kw} {{
        eprintln!("Decode error: {{:?}}", e);
        std::process::exit(10);
    }}"""

    # The accessor check (script/unictest_accessor.py), std-io only in this prototype: the
    # same program run again with --accessor copies the decoded object through its getters
    # and setters into a new one, and prints the result.
    accessor_branch = ""
    if accessor_call is not None:
        accessor_branch = f"""
    if args.iter().any(|a| a == "--accessor") {{
        let mut reader = Cursor::new(&input_data);
        let mut a = test_runner::{type_name}::default();
        #[allow(unused_mut)]
        let mut expected = Vec::new();
        if a.decode(&mut reader).is_err() || a.encode(&mut Cursor::new(&mut expected)).is_err() {{
            accessor_check::print_status("skipped", "decode -> encode failed");
            std::process::exit(0);
        }}
        let mut r = accessor_check::R::default();
        let mut b = accessor_check::copy_{accessor_id}(&a, &mut r);
        let mut got = Vec::new();
        let encode_error = b.encode(&mut Cursor::new(&mut got)).err().map(|e| format!("{{:?}}", e));
        accessor_check::print(&r, &accessor_check::hex(&expected), &accessor_check::hex(&got), encode_error);
        // the calls of the input (unictest_accessor.write_calls_file): `name arg...` per line
        if let Some(pos) = args.iter().position(|a| a == "--calls") {{
            let text = fs::read_to_string(&args[pos + 1]).unwrap_or_default();
            let encode = |a: &mut test_runner::{type_name}| {{
                let mut out = Vec::new();
                a.encode(&mut Cursor::new(&mut out)).map(|_| accessor_check::hex(&out)).map_err(|e| format!("{{:?}}", e))
            }};
            for line in text.lines() {{
                let mut words = line.split_whitespace();
                let name = words.next().unwrap_or("");
                let call_args: Vec<i128> = words.map(|w| w.parse().unwrap_or(0)).collect();
                let before = encode(&mut a);
                let returned = accessor_check::{accessor_call}(&mut a, name, &call_args);
                let after = encode(&mut a);
                let mut fields = vec![format!("\\"before\\":{{}}", accessor_check::json_str(&before.clone().unwrap_or_default()))];
                match (&returned, &after) {{
                    (Err(e), _) => fields.push(format!("\\"error\\":{{}}", accessor_check::json_str(e))),
                    (Ok(v), Err(e)) => {{
                        fields.push(format!("\\"returned\\":{{}}", accessor_check::json_str(v)));
                        fields.push(format!("\\"encode_error\\":{{}}", accessor_check::json_str(e)));
                    }}
                    (Ok(v), Ok(h)) => {{
                        fields.push(format!("\\"returned\\":{{}}", accessor_check::json_str(v)));
                        fields.push(format!("\\"encoded\\":{{}}", accessor_check::json_str(h)));
                    }}
                }}
                println!("CALL_RESULT {{{{{{}}}}}}", fields.join(","));
            }}
        }}
        std::process::exit(0);
    }}
"""

    # What an earlier decode left in the object must not be seen after the next one, also when
    # the earlier one failed.
    if option_set == "zero-copy":
        decode_again = "target.decode_direct(&input_data[..len], &mut 0usize)"
    else:
        decode_again = f"target.decode(&mut Cursor::new(&input_data[..len])){await_kw}"
    again_block = f"""    for len in [input_data.len() / 2, input_data.len()] {{
        let result = {decode_again};
        if len == input_data.len() {{
            if let Err(e) = result {{
                eprintln!("Error of a second decode into the same object: {{:?}}", e);
                std::process::exit(30);
            }}
        }}
    }}
    let mut again_buf = Vec::new();
    if let Err(e) = target.encode(&mut Cursor::new(&mut again_buf)){await_kw} {{
        eprintln!("Encode error after a second decode into the same object: {{:?}}", e);
        std::process::exit(30);
    }}
    if again_buf != output_buf {{
        eprintln!("A second decode into the same object gives another value: {{:02x?}}", again_buf);
        std::process::exit(30);
    }}"""

    return f"""    let input_path = &args[1];
    let output_path = &args[2];

    let input_data = match fs::read(input_path) {{
        Ok(data) => data,
        Err(e) => {{
            eprintln!("Failed to read input file '{{}}': {{}}", input_path, e);
            std::process::exit(1);
        }}
    }};
{accessor_branch}{decode_block}

    let mut output_buf = Vec::new();
    if let Err(e) = target.encode(&mut Cursor::new(&mut output_buf)){await_kw} {{
        eprintln!("Encode error: {{:?}}", e);
        std::process::exit(20);
    }}

    if let Err(e) = fs::write(output_path, &output_buf) {{
        eprintln!("Failed to write output file '{{}}': {{}}", output_path, e);
        std::process::exit(1);
    }}

{again_block}

    // success
    std::process::exit(0);
"""


MAIN_HEAD = """
use std::fs;
use std::io::Cursor;
use std::env;
use test_runner;
"""


def main_attr(option_set: str) -> str:
    if is_async_set(option_set):
        return '#[tokio::main(flavor = "current_thread")]\nasync fn main'
    return "fn main"


# The program of a format alone
def main_code(type_name: str, option_set: str, accessor_id, accessor_module: str) -> str:
    accessor_call = "call" if accessor_module else None
    return MAIN_HEAD + f"""
{main_attr(option_set)}() {{
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {{
        eprintln!("Usage: {{}} <input_file> <output_file>", args[0]);
        std::process::exit(1);
    }}

{test_body(type_name, option_set, accessor_id, accessor_call)}}}
""" + accessor_module


# The program of all the formats of the source: its fourth argument (after the input and the
# output) names the format. formats: (format, its name in the code, id of its accessor or None)
def main_all_code(formats: list[tuple[str, str, object]], option_set: str, accessor_module: str) -> str:
    async_kw = "async " if is_async_set(option_set) else ""
    await_kw = ".await" if is_async_set(option_set) else ""
    code = MAIN_HEAD
    for i, (_, type_name, accessor_id) in enumerate(formats):
        accessor_call = f"call_{accessor_id}" if accessor_id is not None else None
        code += f"""
#[allow(unreachable_code)]
{async_kw}fn run_test_{i}(args: Vec<String>) {{
{test_body(type_name, option_set, accessor_id, accessor_call)}}}
"""
    code += f"""
{main_attr(option_set)}() {{
    let args: Vec<String> = env::args().collect();
    if args.len() < 4 {{
        eprintln!("Usage: {{}} <input_file> <output_file> <format>", args[0]);
        std::process::exit(1);
    }}
    match args[3].as_str() {{
"""
    for i, (format_name, _, _) in enumerate(formats):
        code += f"        {json.dumps(format_name)} => run_test_{i}(args){await_kw},\n"
    code += """        other => {
            eprintln!("no test of the format {}", other);
            std::process::exit(2);
        }
    }
}
"""
    return code + accessor_module


# Build the project in proj_dir: lib.rs is the generated code, main.rs the test program. accessor:
# a main.rs with the accessor check to try first, or None. Keeps the executable and drops target/.
def build_project(proj_dir: pathlib.Path, target_file: pathlib.Path, option_set: str, executable_path: pathlib.Path,
                  main_rs: str, main_rs_accessor: str | None) -> subprocess.CompletedProcess:
    is_async = is_async_set(option_set)
    cargo_toml = CARGO_TOML
    if is_async:
        # Minimal features only: current-thread runtime + macros + async io
        # traits. Avoids tokio's networking stack (mio/WinSock) which is heavy
        # to compile and unnecessary for byte-buffer round-trip tests.
        cargo_toml += TOKIO_DEPENDENCY
    src_dir = proj_dir / "src"
    os.mkdir(src_dir)
    (proj_dir / "Cargo.toml").write_text(cargo_toml, encoding="utf-8")
    shutil.copyfile(target_file, src_dir / "lib.rs")

    def build(source):
        (src_dir / "main.rs").write_text(source, encoding="utf-8")
        if is_async:
            return build_with_rustc()
        return subprocess.run(
            ["cargo", "build", "--color=never"],
            cwd=proj_dir,
            capture_output=True,
            text=True,
            # nothing is built twice here, and the incremental data is large
            env={**os.environ, "CARGO_INCREMENTAL": "0"},
        )

    def build_with_rustc():
        # rustc as cargo calls it, with the tokio of the run (build_tokio)
        tokio = build_tokio(target_file.parent.parent / "rust_tokio_deps")
        if isinstance(tokio, subprocess.CompletedProcess):
            return tokio
        os.makedirs(proj_dir / "target" / "debug", exist_ok=True)
        lib = subprocess.run(
            ["rustc", *RUSTC_FLAGS, "src/lib.rs", "--crate-type", "lib", "--out-dir", "target", *tokio],
            cwd=proj_dir, capture_output=True, text=True,
        )
        if lib.returncode != 0:
            return lib
        return subprocess.run(
            ["rustc", *RUSTC_FLAGS, "src/main.rs", "--crate-type", "bin", "-o", f"target/debug/{executable_path.name}",
             *tokio, "--extern", "test_runner=target/libtest_runner.rlib"],
            cwd=proj_dir, capture_output=True, text=True,
        )

    if main_rs_accessor is not None:
        result = build(main_rs_accessor)
        if result.returncode != 0:
            # the check does not compile: keep the decode -> encode check, built without it
            (proj_dir / "accessor_compile_error.txt").write_text((result.stdout or "") + (result.stderr or ""), encoding="utf-8")
            plain = build(main_rs)
            if plain.returncode == 0:
                result = plain
            else:
                # the generated code itself does not compile: report that, not the check
                (proj_dir / "accessor_compile_error.txt").unlink()
                result = plain
    else:
        result = build(main_rs)
    # Keep the executable (and its .pdb) and drop the rest of target/: a run
    # has hundreds of these projects, and together they fill a small disk.
    target_dir = proj_dir / "target"
    if result.returncode == 0:
        for name in (executable_path.name, "test_runner.pdb"):
            built = target_dir / "debug" / name
            if built.exists():
                shutil.move(built, proj_dir / name)
    shutil.rmtree(target_dir, ignore_errors=True)
    return result


def main():
    TEST_TARGET_FILE = sys.argv[1]
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    TEST_TARGET_FORMAT = sys.argv[4]
    OPTION_SET_NAME = sys.argv[5]
    assert OPTION_SET_NAME in (
        "std-io",
        "zero-copy",
        "async",
        "async-zero-copy",
    ), "Expected OPTION_SET_NAME to be 'std-io', 'zero-copy', 'async', or 'async-zero-copy'"
    # async-zero-copy exercises the async (non-direct) Cow path: the reader owns
    # the bytes so decode reads into Cow::Owned; decode_direct (true zero-copy)
    # stays sync and is covered by the plain zero-copy set.

    print(f"Testing {TEST_TARGET_FILE} with {INPUT_FILE} and {OUTPUT_FILE} (option_set={OPTION_SET_NAME})")

    target_file = pathlib.Path(TEST_TARGET_FILE).resolve()
    executable_name = "test_runner.exe" if os.name == "nt" else "test_runner"
    # the name in the code may differ from the one of the .bgn (Option_ for Option)
    type_name = unictest_names.generated_name(target_file, TEST_TARGET_FORMAT)

    accessor_off = os.environ.get("UNICTEST_ACCESSOR", "1") == "0"
    accessor_structs = unictest_accessor.load(target_file.parent / "test_info.json")

    def accessor_entry_of(name):
        return unictest_accessor.find_struct(accessor_structs, name) if accessor_structs else None

    accessor_entry = accessor_entry_of(type_name)
    accessor_skip = None
    if accessor_off:
        accessor_skip = "turned off (UNICTEST_ACCESSOR=0)"
    elif OPTION_SET_NAME != "std-io":
        accessor_skip = f"option set {OPTION_SET_NAME} (std-io only)"
    elif accessor_structs is None:
        accessor_skip = "no accessor list in the test info"
    elif accessor_entry is None:
        accessor_skip = f"no accessor list of {TEST_TARGET_FORMAT}"

    # The program of all the formats of the source, built once for all its inputs
    # (unictest_compile): the first test builds it, and the others wait for it. When it does not
    # compile (the code of one format, or the accessor check of one), each format is built alone,
    # as below, so that a format fails only its own inputs.
    result = None
    formats = unictest_compile.candidate_formats(target_file.parent, TEST_TARGET_FORMAT)
    if formats is not None and len(formats) > 1:
        all_dir = target_file.parent / f"{target_file.stem}_all_formats_cargo_proj"
        all_exe = all_dir / executable_name
        with_accessor = not accessor_off and OPTION_SET_NAME == "std-io" and accessor_structs is not None
        programs = []
        for f in formats:
            name = unictest_names.generated_name(target_file, f)
            entry = accessor_entry_of(name) if with_accessor else None
            programs.append((f, name, entry))
        entries = [e for _, _, e in programs if e]
        accessor_module = unictest_accessor.rust_code(accessor_structs, "test_runner", entries) if entries else ""
        main_rs = main_all_code([(f, n, e["id"] if e else None) for f, n, e in programs], OPTION_SET_NAME, accessor_module)

        def compile_all(proj_dir: pathlib.Path) -> subprocess.CompletedProcess:
            return build_project(proj_dir, target_file, OPTION_SET_NAME, all_exe, main_rs, None)

        print("\nCompiling generated rust code with the test program of all the formats of the source...")
        all_result = unictest_compile.compile_once(all_dir, compile_all)
        if all_result.returncode == 0:
            result = all_result
            proj_dir = all_dir
            executable_path = all_exe
        else:
            print(f"UNICTEST_COMPILE_ONCE: the program of the {len(formats)} formats of the source does not compile; building {TEST_TARGET_FORMAT} alone", flush=True)

    if result is None:
        format_name = re.sub(r"\W+", "_", TEST_TARGET_FORMAT)
        proj_dir = target_file.parent / f"{target_file.stem}_{format_name}_cargo_proj"
        executable_path = proj_dir / executable_name
        accessor_module = ""
        if accessor_skip is None:
            accessor_module = unictest_accessor.rust_code(accessor_structs, "test_runner", accessor_entry)
        main_rs_plain = main_code(type_name, OPTION_SET_NAME, None, "")
        main_rs_accessor = main_code(type_name, OPTION_SET_NAME, accessor_entry["id"], accessor_module) if accessor_module else None

        def compile_project(proj_dir: pathlib.Path) -> subprocess.CompletedProcess:
            return build_project(proj_dir, target_file, OPTION_SET_NAME, executable_path, main_rs_plain, main_rs_accessor)

        print("\nCompiling generated rust code...")
        result = unictest_compile.compile_once(proj_dir, compile_project)
    if result.returncode != 0:
        print("Rust compilation failed!")
        print(result.stdout)
        print(result.stderr)
        if not accessor_off:
            print("UNICTEST_ACCESSOR: skipped: the generated code does not compile | copied=0 absent=0 skipped=-", flush=True)
        # cargo prints its diagnostics (error[E0308]: ...) on stdout, so combine
        # both streams as the reason text; pick_line prefers the error line.
        unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""), code=1)

    print("Compilation successful.")
    # Run the compiled test executable
    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "cppvsdbg" if os.name == "nt" else "cppdbg",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2rust unictest ({TEST_TARGET_FORMAT})",
                "program": os.path.abspath(executable_path),
                "args": [
                    INPUT_FILE,
                    OUTPUT_FILE,
                    TEST_TARGET_FORMAT,
                ],
            },
            indent=4,
        )
    )

    print(f"\nRunning compiled test: {executable_path}")
    proc = subprocess.run(
        [
            str(executable_path),
            INPUT_FILE,
            OUTPUT_FILE,
            TEST_TARGET_FORMAT,
        ],
        capture_output=True,
        text=True,
    )

    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)

    # the first error of rustc (pick_line takes `Error::X` in a quoted line for one)
    unictest_accessor.run_check(proc.returncode, accessor_skip, proj_dir / "accessor_compile_error.txt",
                                [str(executable_path), INPUT_FILE, OUTPUT_FILE + ".accessor", TEST_TARGET_FORMAT], OUTPUT_FILE, r"\s*error(\[E\d+\])?:")

    if proc.returncode != 0:
        print(f"Test executable failed with exit code {proc.returncode}")
        # main.rs prints "Decode error: X" / "Encode error: X" to stderr and
        # exits 10 / 20; map that to the phase, reason is that stderr line.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)

    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
