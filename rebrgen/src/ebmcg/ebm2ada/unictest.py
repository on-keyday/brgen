#!/usr/bin/env python3
# Test logic for ebm2ada
import hashlib
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

import unictest_accessor
import unictest_compile
import unictest_names
import unictest_report

PACKAGE = "Bgn_Format"  # the default of ebm2ada
# -gnata: the preconditions and the assertions are checked, too
COMPILE_ERROR = "accessor_compile_error.txt"  # the errors with the code of the accessor check
FLAGS = ["-gnat2022", "-gnata", "-gnatwn", "-O0"]


def main_program(target_file: pl.Path, formats: list[str], accessor: bool) -> str:
    """decode -> encode of the format that the first argument names. accessor: with a fourth argument
    --accessor, it runs the accessor check (script/unictest_accessor.py) in place of that."""
    accessor_branch = """   if Ada.Command_Line.Argument_Count > 3 and then Ada.Command_Line.Argument (4) = "--accessor" then
      Accessor_Check.Run (Format, Data, (if Ada.Command_Line.Argument_Count > 5 then Ada.Command_Line.Argument (6) else ""));
      return;
   end if;
""" if accessor else ""
    branches = "\n".join(
        f"""   if Format = "{name}" then
      declare
         Object : {PACKAGE}.{unictest_names.generated_name(target_file, name)};
      begin
         {PACKAGE}.Decode (Object, Data, Input, St);
         if not St.Ok then
            Leave ("Decode error: ", 10);
            return;
         end if;
         {PACKAGE}.Encode (Object, Output, St);
         if not St.Ok then
            Leave ("Encode error: ", 20);
            return;
         end if;
      end;
   end if;"""
        for name in formats
    )
    return f"""with Ada.Command_Line;
with Ada.Streams.Stream_IO;
with Ada.Text_IO;
{"with Accessor_Check;" if accessor else ""}
with Bgn;
with {PACKAGE};

procedure Test_Main is
   package IO renames Ada.Streams.Stream_IO;

   Format : constant String := Ada.Command_Line.Argument (1);

   function Read_File (Name : String) return Bgn.Bytes is
      File : IO.File_Type;
   begin
      IO.Open (File, IO.In_File, Name);
      return Content : Bgn.Bytes (0 .. Natural (IO.Size (File)) - 1) do
         Bgn.Bytes'Read (IO.Stream (File), Content);
         IO.Close (File);
      end return;
   end Read_File;

   procedure Write_File (Name : String; Content : Bgn.Bytes) is
      File : IO.File_Type;
   begin
      IO.Create (File, IO.Out_File, Name);
      Bgn.Bytes'Write (IO.Stream (File), Content);
      IO.Close (File);
   end Write_File;

   Data   : constant Bgn.Bytes := Read_File (Ada.Command_Line.Argument (2));
   Input  : Bgn.Cursor := Bgn.Start (Data);
   Output : Bgn.Byte_Vector;
   St     : Bgn.Status;

   procedure Leave (What : String; Code : Ada.Command_Line.Exit_Status) is
   begin
      Ada.Text_IO.Put_Line (Ada.Text_IO.Standard_Error, What & St.Kind'Image & ": " & Bgn.Image (St));
      Ada.Command_Line.Set_Exit_Status (Code);
   end Leave;
begin
{accessor_branch}{branches}
   Write_File (Ada.Command_Line.Argument (3), Bgn.Byte_Vectors.To_Bytes (Output));
end Test_Main;
"""


def run(cmd: list[str], cwd: pl.Path) -> sp.CompletedProcess:
    print(f"Running: {' '.join(cmd)}", flush=True)
    return sp.run(cmd, cwd=cwd, capture_output=True, text=True, errors="replace")


def compiled_runtime(build_dir: pl.Path) -> sp.CompletedProcess:
    """Puts the object of the package Bgn, which is the same for every source, into build_dir."""
    names = ("bgn.ads", "bgn.adb")
    key = hashlib.sha256(b"\0".join((build_dir / n).read_bytes() for n in names) + " ".join(FLAGS).encode()).hexdigest()[:16]
    cache = pl.Path(tempfile.gettempdir()) / f"ebm2ada_runtime_{os.getuid()}_{key}"

    def compile_runtime(directory: pl.Path) -> sp.CompletedProcess:
        for n in names:
            shutil.copy2(build_dir / n, directory / n)
        return run(["gnatmake", "-q", "-c", *FLAGS, "bgn.adb"], directory)

    result = unictest_compile.compile_once(cache, compile_runtime)
    if result.returncode == 0:
        for n in (*names, "bgn.ali", "bgn.o"):
            shutil.copy2(cache / n, build_dir / n)
    return result


def accessor_entries(target_file: pl.Path, formats: list[str]):
    """(the accessor list, {format: its struct}, the reason why there is no check of the first format)"""
    if os.environ.get("UNICTEST_ACCESSOR", "1") == "0":
        return None, {}, "turned off (UNICTEST_ACCESSOR=0)"
    structs = unictest_accessor.load(target_file.parent / "test_info.json")
    if structs is None:
        return None, {}, "no accessor list in the test info"
    found = {f: unictest_accessor.find_struct(structs, unictest_names.generated_name(target_file, f)) for f in formats}
    entries = {f: s for f, s in found.items() if s is not None}
    return structs, entries, None if formats[0] in entries else f"no accessor list of {formats[0]}"


def compile_formats(target_file: pl.Path, formats: list[str]):
    def compile_in(build_dir: pl.Path) -> sp.CompletedProcess:
        source = build_dir / "generated.ada"
        shutil.copyfile(target_file, source)
        chop = run(["gnatchop", "-gnat2022", "-q", "-w", source.name], build_dir)
        if chop.returncode != 0:
            return chop
        runtime = compiled_runtime(build_dir)
        if runtime.returncode != 0:
            return runtime

        def compile_main(accessor: bool) -> sp.CompletedProcess:
            # gnatmake looks at the time of the source, in seconds: a second test_main.adb can look unchanged
            for name in ("test_main.ali", "test_main.o"):
                (build_dir / name).unlink(missing_ok=True)
            (build_dir / "test_main.adb").write_text(main_program(target_file, formats, accessor), encoding="utf-8")
            return run(["gnatmake", "-q", *FLAGS, "test_main.adb"], build_dir)

        structs, entries, _ = accessor_entries(target_file, formats)
        if entries:
            try:
                files = unictest_accessor.ada_code(structs, entries, target_file.read_text(encoding="utf-8"), PACKAGE)
                for name, content in files.items():
                    (build_dir / name).write_text(content, encoding="utf-8")
                result = compile_main(True)
                errors = result.stdout + result.stderr
            except (KeyError, ValueError) as e:
                # the list says what the package does not have
                errors = f"error: the accessor list and the package differ: {e!r}"
            if not errors:
                return result
            (build_dir / COMPILE_ERROR).write_text(errors, encoding="utf-8")
        return compile_main(False)

    return compile_in


def main():
    target_file = pl.Path(sys.argv[1]).resolve()
    input_file = sys.argv[2]
    output_file = sys.argv[3]
    format_name = sys.argv[4]
    print(f"Testing {target_file} with {input_file} and {output_file}")

    if shutil.which("gnatmake") is None or shutil.which("gnatchop") is None:
        unictest_report.fail("compile", "no gnatmake or gnatchop on PATH", code=1)
        sys.exit(1)

    # one program for all of the formats of the source
    formats = unictest_compile.candidate_formats(target_file.parent, format_name)
    build_dir = target_file.parent / ("ada_build" if formats else f"ada_build_{format_name}")
    compiled = unictest_compile.compile_once(build_dir, compile_formats(target_file, formats or [format_name]))
    exe = build_dir / "test_main"
    if compiled.returncode != 0 or not exe.exists():
        errors = compiled.stdout + compiled.stderr
        print(errors)
        unictest_report.fail("compile", errors, code=1)
        sys.exit(1)

    cmd = [exe.as_posix(), format_name, input_file, output_file]
    print(f"\nRunning: {' '.join(cmd)}", flush=True)
    try:
        proc = sp.run(cmd, capture_output=True, text=True, errors="replace", timeout=60)
    except sp.TimeoutExpired:
        unictest_report.fail("run", "the program does not end", code=1)
        sys.exit(1)
    if proc.stdout:
        print("--- stdout ---")
        print(proc.stdout)
    if proc.stderr:
        print("--- stderr ---")
        print(proc.stderr)

    def check_accessors():
        unictest_accessor.run_check(proc.returncode, accessor_entries(target_file, [format_name])[2], build_dir / COMPILE_ERROR,
                                    cmd, output_file, error_line=r".*\.ad[bs]:\d+:\d+: (?!warning)|error:")

    if proc.returncode != 0:
        check_accessors()  # says that there is none
        print(f"Test program failed with exit code {proc.returncode}")
        # The program prints "Decode error: X" / "Encode error: X" to stderr and exits 10 / 20.
        # An exception is a crash: not 10 nor 20
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr, code=proc.returncode)
    check_accessors()
    sys.exit(proc.returncode)


if __name__ == "__main__":
    main()
