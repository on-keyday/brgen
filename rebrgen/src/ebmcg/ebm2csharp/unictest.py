#!/usr/bin/env python3
# Test logic for ebm2csharp: compile the generated module with the dotnet SDK
# and run a decode -> re-encode round trip against the input file.
import json
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys

import unictest_compile
import unictest_names
import unictest_report

CSPROJ = """<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>net8.0</TargetFramework>
    <RollForward>LatestMajor</RollForward>
    <Nullable>disable</Nullable>
    <ImplicitUsings>disable</ImplicitUsings>
    <AssemblyName>csharp_proj</AssemblyName>
    <StartupObject>Program</StartupObject>
  </PropertyGroup>
</Project>
"""


KIND = """    // the kind is not in the text of a BgnError
    static string Kind(System.Exception e) { return e is BgnGenerated.BgnError b ? b.Kind + ": " : ""; }
"""


def driver_body(format_name: str) -> str:
    return f"""        byte[] input = System.IO.File.ReadAllBytes(args[0]);
        BgnGenerated.{format_name} obj = new BgnGenerated.{format_name}();
        // Round-trip through the System.IO.Stream overloads so both the
        // stream boundary and the underlying BgnInput/BgnOutput codec are
        // exercised.
        try {{
            obj.decode(new System.IO.MemoryStream(input));
        }} catch (System.Exception e) {{
            System.Console.Error.WriteLine("Decode error: " + Kind(e) + e);
            return 10;
        }}
        System.IO.MemoryStream outMs = new System.IO.MemoryStream();
        try {{
            obj.encode(outMs);
        }} catch (System.Exception e) {{
            System.Console.Error.WriteLine("Encode error: " + Kind(e) + e);
            return 20;
        }}
        System.IO.File.WriteAllBytes(args[1], outMs.ToArray());
        System.Console.WriteLine("Round-trip succeeded, wrote " + outMs.Length + " bytes");
        return 0;
"""


def driver(format_name: str) -> str:
    return "public class Program {\n" + KIND + "    public static int Main(string[] args) {\n" + driver_body(format_name) + "    }\n}\n"


# One test program for all the formats of the source: the third argument names the format (its
# name in the .bgn; class_name gives the name of its class in the code)
def driver_all(formats: list[str], class_name) -> str:
    code = "public class Program {\n" + KIND
    for i, format_name in enumerate(formats):
        code += f"    static int BgnTest{i}(string[] args) {{\n" + driver_body(class_name(format_name)) + "    }\n"
    code += "    public static int Main(string[] args) {\n        switch (args[2]) {\n"
    for i, format_name in enumerate(formats):
        code += f'            case "{format_name}": return BgnTest{i}(args);\n'
    code += '            default:\n                System.Console.Error.WriteLine("no test of the format " + args[2]);\n                return 2;\n'
    code += "        }\n    }\n}\n"
    return code


def main():
    TEST_TARGET_FILE = sys.argv[1]  # The generated .cs file
    INPUT_FILE = sys.argv[2]
    OUTPUT_FILE = sys.argv[3]
    FORMAT_NAME = sys.argv[4]  # the name of the format in the .bgn
    # the name of the format in the code (type_names of the test info: データ is u30c7u30fcu30bf, ADR 0044)
    TEST_TARGET_FORMAT = unictest_names.generated_name(TEST_TARGET_FILE, FORMAT_NAME)  # The format (nested class) name
    OPTION_SET_NAME = sys.argv[5]
    ADDITIONAL_ARGS = sys.argv[6:] if len(sys.argv) > 6 else []

    target = pl.Path(TEST_TARGET_FILE).resolve()

    env = dict(os.environ)
    env.setdefault("DOTNET_CLI_TELEMETRY_OPTOUT", "1")
    env.setdefault("DOTNET_NOLOGO", "1")
    # dotnet emits localized messages in the console codepage on Windows while
    # compiler snippets stay UTF-8; force English + decode as UTF-8 so the
    # capture never dies with UnicodeDecodeError (cp932).
    env.setdefault("DOTNET_CLI_UI_LANGUAGE", "en")

    def compiler(driver_src: str):
        def compile_project(proj_dir: pl.Path) -> sp.CompletedProcess:
            shutil.copyfile(target, proj_dir / "BgnGenerated.cs")
            with open(proj_dir / "Program.cs", "w", encoding="utf-8") as f:
                f.write(driver_src)
            with open(proj_dir / "csharp_proj.csproj", "w", encoding="utf-8") as f:
                f.write(CSPROJ)
            return sp.run(
                ["dotnet", "build", "-nologo", "-v", "quiet"],
                cwd=proj_dir,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=env,
            )

        return compile_project

    # One project for all the formats of the source, built once for all its inputs. If it does
    # not build, each format has its own project, so that a format that does not compile fails
    # only its own inputs.
    result = None
    run_format = []
    formats = unictest_compile.candidate_formats(target.parent, FORMAT_NAME)
    if formats is not None:
        proj_dir = target.parent / f"{target.stem}_all_formats_csharp_proj"
        result = unictest_compile.compile_once(proj_dir, compiler(driver_all(formats, lambda f: unictest_names.generated_name(TEST_TARGET_FILE, f))))
        if result.returncode == 0:
            run_format = [FORMAT_NAME]
        else:
            result = None
    if result is None:
        proj_dir = target.parent / f"{target.stem}_{TEST_TARGET_FORMAT}_csharp_proj"
        result = unictest_compile.compile_once(proj_dir, compiler(driver(TEST_TARGET_FORMAT)))

    print(
        f"Testing ebm2csharp ({OPTION_SET_NAME}): format={TEST_TARGET_FORMAT}, "
        f"project={proj_dir.name}",
        flush=True,
    )

    if result.returncode != 0:
        print("dotnet build failed!")
        print(result.stdout)
        print(result.stderr)
        unictest_report.fail("compile", (result.stdout or "") + (result.stderr or ""))

    print("Compilation successful.")

    dll_path = proj_dir / "bin" / "Debug" / "net8.0" / "csharp_proj.dll"
    files = [os.path.abspath(INPUT_FILE), os.path.abspath(OUTPUT_FILE)]
    cmd = ["dotnet", str(dll_path)] + files + run_format
    print(f"Running: {' '.join(cmd)}", flush=True)
    print("for VSCode debugging")
    print(
        json.dumps(
            {
                "type": "coreclr",
                "request": "launch",
                "cwd": os.getcwd(),
                "name": f"Debug ebm2csharp unictest ({TEST_TARGET_FORMAT})",
                "program": "dotnet",
                "args": [str(dll_path)] + files + run_format,
            },
            indent=4,
        )
    )

    try:
        # A miscompiled decoder can spin forever; don't wedge the whole batch.
        proc = sp.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60, env=env)
    except sp.TimeoutExpired as e:
        sys.stdout.write(e.stdout or "")
        unictest_report.fail("run", "driver timed out after 60s (likely infinite decode loop)", code=1)
    sys.stdout.write(proc.stdout or "")
    sys.stderr.write(proc.stderr or "")
    if proc.returncode != 0:
        # The driver exits 10 on decode error, 20 on encode error (stderr
        # carries "Decode error: ..." etc.); anything else is 'run'.
        phase = {10: "decode", 20: "encode"}.get(proc.returncode, "run")
        unictest_report.fail(phase, proc.stderr or proc.stdout, code=proc.returncode)


if __name__ == "__main__":
    main()
