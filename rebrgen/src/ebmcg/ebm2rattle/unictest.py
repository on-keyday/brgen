#!/usr/bin/env python3
# Test logic for ebm2rattle
#
# Without EBM2RATTLE_COMPILER this uses rustc: the generated code is Rust that Rattle should accept too,
# but a success with rustc says nothing about Rattle itself. As in the Rust dialect of Rattle, an
# overflow panics and a panic aborts.
#
# check_with_rattle.py sets EBM2RATTLE_COMPILER (the `rattle` executable) and EBM2RATTLE_LIBRARY (the
# folder that holds core/core.rti and the others), and then Rattle compiles, without proofs.
import json
import os
import pathlib
import re
import subprocess
import sys

import unictest_accessor
import unictest_compile
import unictest_names
import unictest_report

RUSTC_FLAGS = ["--edition=2024", "-A", "warnings", "-C", "panic=abort", "-C", "overflow-checks=on", "-C", "debuginfo=0"]

MAIN_RS = (pathlib.Path(__file__).parent / "test_main.rs").read_text(encoding="utf-8")

ACCESSOR_BRANCH = """
    if args.iter().any(|a| a == "--accessor") {
        let hex = |e: Result<Vec<u8>, test_runner::Error>| e.map(|v| accessor_check::hex(&v)).map_err(|e| format!("{:?}", e));
        let decoded = decode(&data);
        let expected = decoded.as_ref().ok().and_then(|a| a.encode_to_vec().ok());
        let (Ok(mut a), Some(expected)) = (decoded, expected) else {
            accessor_check::print_status("skipped", "decode -> encode failed");
            return;
        };
        let mut r = accessor_check::R::default();
        let b = accessor_check::copy_ENTRY_ID(&a, &mut r);
        let got = hex(b.encode_to_vec());
        accessor_check::print(&r, &accessor_check::hex(&expected), &got.clone().unwrap_or_default(), got.err());
        // the calls of the input (unictest_accessor.write_calls_file): `name arg...` per line
        if let Some(pos) = args.iter().position(|a| a == "--calls") {
            let text = std::fs::read_to_string(&args[pos + 1]).unwrap_or_default();
            for line in text.lines() {
                let mut words = line.split_whitespace();
                let name = words.next().unwrap_or("");
                let call_args: Vec<i128> = words.map(|w| w.parse().unwrap_or(0)).collect();
                let before = hex(a.encode_to_vec());
                let returned = accessor_check::call(&mut a, name, &call_args);
                let after = hex(a.encode_to_vec());
                let mut fields = vec![format!("\\"before\\":{}", accessor_check::json_str(&before.unwrap_or_default()))];
                match (&returned, &after) {
                    (Err(e), _) | (_, Err(e)) => fields.push(format!("\\"error\\":{}", accessor_check::json_str(e))),
                    (Ok(v), Ok(h)) => {
                        fields.push(format!("\\"returned\\":{}", accessor_check::json_str(v)));
                        fields.push(format!("\\"encoded\\":{}", accessor_check::json_str(h)));
                    }
                }
                println!("CALL_RESULT {{{}}}", fields.join(","));
            }
        }
        return;
    }
"""


def compile_with_rustc(project: pathlib.Path, source: pathlib.Path, main_rs: str, main_plain: str):
    (project / "lib.rs").write_text(source.read_text(encoding="utf-8"), encoding="utf-8")
    library = subprocess.run(
        ["rustc", *RUSTC_FLAGS, "--crate-name", "test_runner", "--crate-type", "lib", "lib.rs"],
        cwd=project, capture_output=True, text=True,
    )
    if library.returncode != 0:
        return library

    def program(text):
        (project / "main.rs").write_text(text, encoding="utf-8")
        return subprocess.run(
            ["rustc", *RUSTC_FLAGS, "--crate-name", "test_main", "main.rs", "-o", "test_main", "--extern", "test_runner=libtest_runner.rlib"],
            cwd=project, capture_output=True, text=True,
        )

    result = program(main_rs)
    if result.returncode != 0 and main_rs != main_plain:
        # the accessor check does not compile: keep the other checks, built without it
        (project / "accessor_compile_error.txt").write_text(result.stderr, encoding="utf-8")
        result = program(main_plain)
    (project / "libtest_runner.rlib").unlink()
    return result


RATTLE_LIBRARY = ["core", "os", "access", "heap", "global", "alloc", "std"]


def compile_with_rattle(project: pathlib.Path, source: pathlib.Path, main_plain: str):
    (project / "test_runner.rs").write_text(source.read_text(encoding="utf-8"), encoding="utf-8")
    (project / "main.rs").write_text("mod test_runner;\n" + main_plain, encoding="utf-8")
    library = pathlib.Path(os.environ["EBM2RATTLE_LIBRARY"])
    return subprocess.run(
        [os.environ["EBM2RATTLE_COMPILER"], "build", "--unproved", "--crate-name", "test_main", "--output", "test_main",
         "--library-crates", ",".join(RATTLE_LIBRARY), *(f"{c}={library / c / c}.rti" for c in RATTLE_LIBRARY), "test_main=main.rs,core,std"],
        cwd=project, capture_output=True, text=True,
    )


def show(proc):
    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)


def main():
    compiler = "rattle" if os.environ.get("EBM2RATTLE_COMPILER") else "rustc"
    target_file = pathlib.Path(sys.argv[1]).resolve()
    input_file, output_file, format_name, option_set = sys.argv[2:6]
    print(f"Testing {target_file} with {input_file} and {output_file} (option_set={option_set}, compiler={compiler})")
    # the name in the code may differ from the one of the .bgn (Option_ for Option)
    type_name = unictest_names.generated_name(target_file, format_name)
    project = target_file.parent / f"{target_file.stem}_{re.sub(r'\W+', '_', format_name)}_{compiler}"

    structs = unictest_accessor.load(target_file.parent / "test_info.json")
    entry = unictest_accessor.find_struct(structs, type_name) if structs else None
    skip = None
    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        skip = "turned off (UNICTEST_ACCESSOR=0)"
    elif compiler != "rustc":
        skip = "only with rustc"
    elif entry is None:
        skip = f"no accessor list of {format_name}"
    main_plain = MAIN_RS.replace("TYPE_NAME", type_name)
    main_rs = main_plain
    if skip is None:
        main_rs = main_plain.replace("    // ACCESSOR_BRANCH\n", ACCESSOR_BRANCH.replace("ENTRY_ID", str(entry["id"])))
        main_rs += unictest_accessor.rust_code(structs, "test_runner", entry)
    main_plain = main_plain.replace("    // ACCESSOR_BRANCH\n", "")
    main_rs = main_rs.replace("    // ACCESSOR_BRANCH\n", "")

    def compile_project(path):
        if compiler == "rattle":
            return compile_with_rattle(path, target_file, main_plain)
        return compile_with_rustc(path, target_file, main_rs, main_plain)

    result = unictest_compile.compile_once(project, compile_project)
    if result.returncode != 0:
        print(f"{compiler} failed!")
        show(result)
        unictest_report.fail("compile", result.stderr or "", code=1)
    executable = str(project / "test_main")

    proc = subprocess.run([executable, input_file, output_file], capture_output=True, text=True)
    show(proc)
    if proc.returncode not in (0, 10):
        phase = {20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode if proc.returncode > 0 else 1)

    # also for an input that is meant to fail: its error must not be a panic
    try:
        wrong = subprocess.run([executable, input_file, "", "--wrong-inputs"], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        unictest_report.fail("run", "a wrong input does not end in 60 seconds", code=1)
    show(wrong)
    if wrong.returncode != 0:
        trace = subprocess.run([executable, input_file, "", "--wrong-inputs", "--trace"], capture_output=True, text=True, timeout=60)
        names = re.findall(r"^wrong input: (.*)$", trace.stderr, re.M) or ["?"]
        reason = " ".join(wrong.stderr.split("note: run with")[0].split())
        unictest_report.fail("run", f"panic (exit {wrong.returncode}) on the wrong input `{names[-1]}`: {reason}", code=1)

    if proc.returncode == 0:
        run_accessor_check(skip, project, executable, input_file, output_file)
        return
    unictest_report.fail("decode", proc.stderr, code=proc.returncode)


def run_accessor_check(skip, project, executable, input_file, output_file):
    """The accessor check, in a process of its own; its result does not change the exit code."""
    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        return
    if skip is not None:
        print(f"UNICTEST_ACCESSOR: skipped: {skip} | copied=0 absent=0 skipped=-", flush=True)
        return
    compile_error = project / "accessor_compile_error.txt"
    if compile_error.exists():
        errors = [ln.strip() for ln in compile_error.read_text(encoding="utf-8").splitlines() if re.match(r"\s*error(\[E\d+\])?:", ln)]
        print(f"UNICTEST_ACCESSOR: fail: compile: {errors[0] if errors else 'unknown'} | copied=0 absent=0 skipped=-", flush=True)
        return
    command = [executable, input_file, output_file + ".accessor", "--accessor"]
    calls = unictest_accessor.find_calls(os.environ["UNICTEST_ORIGINAL_WORK_DIR"], os.environ["UNICTEST_INPUT_NAME"])
    if calls:
        calls_file = output_file + ".calls"
        unictest_accessor.write_calls_file(calls, calls_file)
        command += ["--calls", calls_file]
    proc = subprocess.run(command, capture_output=True, text=True)
    line = unictest_accessor.report_from_output(proc.stdout or "", calls)
    if line is None:
        reason = unictest_report.pick_line(proc.stderr or proc.stdout) or "no result"
        line = f"UNICTEST_ACCESSOR: fail: the accessor run stopped (exit {proc.returncode}): {reason} | copied=0 absent=0 skipped=-"
    print(line, flush=True)


if __name__ == "__main__":
    main()
