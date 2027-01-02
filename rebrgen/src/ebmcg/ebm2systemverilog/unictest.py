#!/usr/bin/env python3
# Test logic for ebm2systemverilog: the generated package and a test module are built with
# `verilator --binary` once for all the formats of the source (ADR 0086), and the program is run
# for each input with the format as a plusarg.
import os
import pathlib as pl
import re
import shutil
import subprocess
import sys

import unictest_compile
import unictest_names
import unictest_report

# The warnings that the generated code has by the rules of SystemVerilog: a value is extended or cut
# to the width of where it goes (the checks of the generated code come first), and `x < 0` of an
# unsigned value is false
VERILATOR_FLAGS = ["-Wno-WIDTH", "-Wno-UNSIGNED", "-Wno-CMPCONST", "-Wno-SHORTREAL"]
# the threads of the C++ compile of one build
BUILD_JOBS = os.environ.get("UNICTEST_VERILATOR_JOBS", "2")


def run_body(package: str, cls: str) -> str:
    return f"""            automatic {package}::{cls} v = new;
            e = v.decode(r);
            if (e != null) begin
                $display("Decode error: %s: %s", e.kind_name(), e.msg);
                code = 10;
            end
            else begin
                e = v.encode(w);
                if (e != null) begin
                    $display("Encode error: %s: %s", e.kind_name(), e.msg);
                    code = 20;
                end
            end
"""


# The test module: reads +in= into a reader, decodes the format of +format=, encodes it, and writes
# +out=. The result is the last line, `BGN_RESULT <code>` (0, 10 decode, 20 encode)
def harness(package: str, names: list[tuple[str, str]]) -> str:
    cases = ""
    for format_name, cls in names:
        cases += f'        "{format_name}": begin\n{run_body(package, cls)}        end\n'
    return f"""module bgn_test_main;
    import {package}::BgnReader, {package}::BgnWriter, {package}::BgnError;
    initial begin
        automatic string in_path, out_path, format;
        automatic BgnReader r = new;
        automatic BgnWriter w = new;
        automatic BgnError e;
        automatic int fd, c;
        automatic int code = 0;
        if (!$value$plusargs("in=%s", in_path) || !$value$plusargs("out=%s", out_path) || !$value$plusargs("format=%s", format)) begin
            $display("usage: +in=FILE +out=FILE +format=NAME");
            $display("BGN_RESULT 2");
            $finish;
        end
        fd = $fopen(in_path, "rb");
        if (fd == 0) begin
            $display("cannot open %s", in_path);
            $display("BGN_RESULT 2");
            $finish;
        end
        c = $fgetc(fd);
        while (c != -1) begin
            r.data.push_back(c[7:0]);
            c = $fgetc(fd);
        end
        $fclose(fd);
        case (format)
{cases}        default: begin
            $display("no test of the format %s", format);
            code = 2;
        end
        endcase
        if (code == 0) begin
            fd = $fopen(out_path, "wb");
            foreach (w.data[i]) $fwrite(fd, "%c", w.data[i]);
            $fclose(fd);
        end
        $display("BGN_RESULT %0d", code);
        $finish;
    end
endmodule
"""


def package_of(target: pl.Path) -> str:
    m = re.search(r"^package (\w+);", target.read_text(encoding="utf-8"), re.M)
    if not m:
        unictest_report.fail("compile", f"no package in {target}", code=1)
        sys.exit(1)
    return m.group(1)


def compiler(target: pl.Path, main_src: str):
    def compile_project(build_dir: pl.Path) -> subprocess.CompletedProcess:
        shutil.copyfile(target, build_dir / "target.sv")
        (build_dir / "test_main.sv").write_text(main_src, encoding="utf-8")
        cmd = ["verilator", "--binary", "-j", BUILD_JOBS, *VERILATOR_FLAGS, "--top-module", "bgn_test_main",
               "--Mdir", "obj", "-o", "main", "target.sv", "test_main.sv"]
        print(f"Running: {' '.join(cmd)}", flush=True)
        proc = subprocess.run(cmd, cwd=build_dir, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if proc.returncode == 0:
            # only the program is needed
            program = build_dir / "obj" / "main"
            shutil.move(program, build_dir / "main")
            shutil.rmtree(build_dir / "obj", ignore_errors=True)
        return proc

    return compile_project


def main():
    target_file, input_file, output_file, format_name = sys.argv[1:5]
    print(f"Testing {target_file} with {input_file} and {output_file}")

    if not shutil.which("verilator"):
        unictest_report.fail("compile", "no verilator on PATH", code=1)
        sys.exit(1)

    target = pl.Path(target_file).resolve()
    package = package_of(target)
    # One program for all the formats of the source. If it does not build, each format has its
    # own, so that a format that does not compile fails only its own inputs.
    result = None
    formats = unictest_compile.candidate_formats(target.parent, format_name)
    if formats is not None:
        names = [(f, unictest_names.generated_name(target, f)) for f in formats]
        build_dir = target.parent / "sv_build_all_formats"
        result = unictest_compile.compile_once(build_dir, compiler(target, harness(package, names)))
        if result.returncode != 0:
            result = None
    if result is None:
        build_dir = target.parent / f"sv_build_{format_name}"
        names = [(format_name, unictest_names.generated_name(target, format_name))]
        result = unictest_compile.compile_once(build_dir, compiler(target, harness(package, names)))
    if result.returncode != 0:
        errors = (result.stdout or "") + (result.stderr or "")
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    program = build_dir / "main"
    cmd = [program.as_posix(), f"+in={os.path.abspath(input_file)}", f"+out={os.path.abspath(output_file)}", f"+format={format_name}"]
    print(f"\nRunning: {' '.join(cmd)}", flush=True)
    try:
        # A miscompiled decoder can loop forever
        proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)
    except subprocess.TimeoutExpired:
        unictest_report.fail("run", "the program did not end in 60 s", code=1)
        sys.exit(1)
    print("--- stdout ---")
    print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)
    m = re.search(r"^BGN_RESULT (\d+)$", proc.stdout, re.M)
    if proc.returncode != 0 or not m:
        unictest_report.fail("run", proc.stdout + proc.stderr, code=1)
        sys.exit(1)
    code = int(m.group(1))
    if code != 0:
        phase = {10: "decode", 20: "encode"}.get(code, "run")
        lines = [l for l in proc.stdout.splitlines() if l.startswith(("Decode error", "Encode error"))]
        unictest_report.fail(phase, "\n".join(lines) or proc.stdout, code=code)
    sys.exit(code)


if __name__ == "__main__":
    main()
