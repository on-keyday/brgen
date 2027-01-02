#!/usr/bin/env python3
"""The code of two .bgn files in one program.

A program may hold the code that a generator writes from two .bgn files: two files in one Go
package, two headers in one C or C++ translation unit (or C++ headers in two units linked together), two files in one Swift module or one
Kotlin package. The names that the generator makes up (tmp123, the helper types of C, the
runtime classes) must then not be the same in both. For each pair of PAIRS and each language,
this generates both files, puts them in one program and only compiles it (no run).

Each result is OK or FAIL with the first error. known.json has the failures that are known,
as "<language> <pair>": a part of the first error. The exit code is 1 when a result is not
the known one: a new failure, another error, or a known failure that is gone (remove it).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/two_formats/run.py [-l go,cpp] [-p unions] [--keep]
"""

import argparse
import json
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))
EXE = ".exe" if os.name == "nt" else ""

# name: (first .bgn, second .bgn). The names of the two .bgn files themselves differ: a
# collision is of a name that the generator makes up.
# The made-up names come from the ids of the EBM (tmp<id>), so whether two files meet depends on
# the pair: "unions" did not meet when it was chosen, the others did (tmp255; tmp1232, tmp1244).
PAIRS = {
    # unions in both: the structs of the arms are unnamed
    "unions": ("src/test/http2_frame_inline_test.bgn", "src/test/nested_match_field.bgn"),
    # small tests with a union each, whose structs of the arms got the same id
    "same_ids": ("src/test/union_field_length.bgn", "src/test/union_fixed_array.bgn"),
    # two formats of example/ that a program may well hold together
    "bson_msgpack": ("../example/bson.bgn", "../example/msgpack.bgn"),
    # a subrange with an offset in both: each has a struct RuntimeState with the whole input
    "runtime_states": ("src/test/subrange_offset.bgn", "../example/net_app/ntlm.bgn"),
}

# pairs of one language only
MORE_PAIRS = {
    "cpp-namespace": {
        # dnssec.bgn imports dns.bgn: each file has the types of dns.bgn
        "same_import": ("../example/dns.bgn", "../example/dnssec.bgn"),
        # a copy of a field in a std::shared_ptr in both: each namespace has overloads of bgn_copy
        "copies": ("src/test/recursive.bgn", "test/array_copy/probe.bgn"),
    },
}


class BuildError(Exception):
    pass


def call(cmd, cwd=None, env=None, timeout=600):
    p = sp.run([str(c) for c in cmd], cwd=cwd, env=env, capture_output=True, text=True, errors="replace", timeout=timeout)
    if p.returncode != 0:
        raise BuildError(first_error(p.stderr + p.stdout))
    return p.stdout


def first_error(text):
    lines = [x.strip() for x in text.splitlines() if x.strip()]
    errors = [i for i, x in enumerate(lines) if re.search(r"error[:\[]|: error\b|\.go:\d+:\d+:", x)]
    if not lines:
        return "no output"
    i = errors[0] if errors else 0
    line = lines[i]
    if line.endswith(":") and i + 1 < len(lines):
        line += " " + lines[i + 1]  # kotlinc: the name is on the next line
    # the place in the work directory is not a part of the message
    return re.sub(r"^\S*?([\w.]+:\d+(?::\d+)?)", r"\1", line)[:300]


def generate(lang, source, out, flags=()):
    ebm = out.with_suffix(".ebm")
    call([TOOLS / f"ebmgen{EXE}", "-i", WORK_DIR / source, "-o", ebm])
    out.write_text(call([TOOLS / f"ebm2{lang}{EXE}", "-i", ebm, *flags]))
    ebm.unlink()


def futils_include():
    futils = pl.Path(json.loads((WORK_DIR / "build_config.json").read_text())["FUTILS_DIR"])
    futils = futils if futils.is_absolute() else WORK_DIR / futils
    return next(p for p in (futils / "src/include", futils / "include") if p.is_dir())


def build_go(a, b, dir):
    generate("go", a, dir / "a.go", ["--package=main"])
    generate("go", b, dir / "b.go", ["--package=main"])
    (dir / "go.mod").write_text("module twoformats\n\ngo 1.21\n")
    (dir / "main.go").write_text("package main\n\nfunc main() {}\n")
    env = dict(os.environ, GOCACHE=str(dir / "gocache"), GOPROXY="off", GOFLAGS="-mod=mod")
    try:
        call(["go", "build", "-o", dir / f"main{EXE}", "."], cwd=dir, env=env)
    finally:
        shutil.rmtree(dir / "gocache", ignore_errors=True)


def build_cpp(a, b, dir):
    generate("cpp", a, dir / "a.hpp")
    generate("cpp", b, dir / "b.hpp")
    (dir / "main.cpp").write_text('#include "a.hpp"\n#include "b.hpp"\nint main() {}\n')
    call(["clang++", "-std=c++20", "-fsyntax-only", "-w", f"-I{futils_include()}", dir / "main.cpp"])


# a definition at the top level of a C++ header: struct / class / enum class <name> ... { ... };
CPP_DEFINITION = re.compile(r"^(?:struct|class|enum class|union) (\w+)[^;{]*\{.*?^\};", re.M | re.S)


def build_cpp_link(a, b, dir):
    """Each header in its own translation unit, linked into one program. A type of one name with
    other members in the two units breaks the one definition rule: the program links, and then
    uses one of the two for both. Such names are listed as a failure."""
    generate("cpp", a, dir / "a.hpp")
    generate("cpp", b, dir / "b.hpp")
    (dir / "a.cpp").write_text('#include "a.hpp"\n')
    (dir / "b.cpp").write_text('#include "b.hpp"\n')
    (dir / "main.cpp").write_text("int main() {}\n")
    command = ["clang++", "-std=c++20", "-w", f"-I{futils_include()}"]
    for unit in ("a", "b", "main"):
        call([*command, "-c", dir / f"{unit}.cpp", "-o", dir / f"{unit}.o"])
    call([*command, dir / "a.o", dir / "b.o", dir / "main.o", "-o", dir / f"main{EXE}"])
    defs = [{m[1]: m[0] for m in CPP_DEFINITION.finditer((dir / f"{h}.hpp").read_text())} for h in ("a", "b")]
    differ = sorted(n for n in defs[0].keys() & defs[1].keys() if defs[0][n] != defs[1][n])
    if differ:
        raise BuildError(f"one definition rule: {len(differ)} types of one name differ in the two units: {', '.join(differ[:8])}")


def build_cpp_namespace(a, b, dir):
    """Each header in a namespace of its own, in one translation unit that names every type of both."""
    main = ['#include "a.hpp"', '#include "b.hpp"']
    for header, source, name in (("a", a, "first"), ("b", b, "two::second")):
        generate("cpp", source, dir / f"{header}.hpp", [f"--namespace={name}"])
        types = [m[1] for m in CPP_DEFINITION.finditer((dir / f"{header}.hpp").read_text())]
        main += [f"static_assert(sizeof({name}::{t}) > 0);" for t in types]
    (dir / "main.cpp").write_text("\n".join([*main, "int main() {}", ""]))
    call(["clang++", "-std=c++20", "-fsyntax-only", "-w", f"-I{futils_include()}", dir / "main.cpp"])


def build_c(a, b, dir):
    generate("c", a, dir / "a.h")
    generate("c", b, dir / "b.h")
    (dir / "main.c").write_text('#include "a.h"\n#include "b.h"\nint main(void) { return 0; }\n')
    call(["clang", "-fsyntax-only", "-w", dir / "main.c"])


def build_c_versions(a, b, dir):
    """The helper types of two files of other versions of ebm2c (or other options) must not
    meet silently: b.h stands for such a file with another hash in EBM_C_HELPERS. The known
    result is the error of the second file."""
    generate("c", a, dir / "a.h")
    generate("c", b, dir / "b.h")
    text = (dir / "b.h").read_text()
    text, n = re.subn(r"(EBM_C_HELPERS(?: !=)?) 0x[0-9a-f]+", r"\1 0x00000001", text)
    if n != 2:
        raise BuildError(f"b.h has {n} places of EBM_C_HELPERS, not 2")
    (dir / "b.h").write_text(text)
    (dir / "main.c").write_text('#include "a.h"\n#include "b.h"\nint main(void) { return 0; }\n')
    call(["clang", "-fsyntax-only", "-w", dir / "main.c"])


def build_swift(a, b, dir):
    generate("swift", a, dir / "a.swift")
    generate("swift", b, dir / "b.swift", ["--no-runtime"])
    swiftc = shutil.which("swiftc") or os.environ.get("SWIFTC") or "swiftc"
    try:
        call([swiftc, "-typecheck", "-suppress-warnings", "-module-cache-path", dir / "module_cache", dir / "a.swift", dir / "b.swift"])
    finally:
        shutil.rmtree(dir / "module_cache", ignore_errors=True)


def build_dart(a, b, dir):
    # two libraries that one file imports: the second takes the error of the first, so its name is not ambiguous
    generate("dart", a, dir / "a.dart")
    generate("dart", b, dir / "b.dart", ["--runtime-import=a.dart"])
    (dir / "main.dart").write_text("import 'a.dart';\nimport 'b.dart';\nvoid main() {\n  print(BgnException('x').kind == BgnErrorKind.unspecified);\n}\n")
    dart = shutil.which("dart") or os.environ.get("DART") or "dart"
    call([dart, "--suppress-analytics", "compile", "kernel", dir / "main.dart", "-o", dir / "main.dill"])


def build_kotlin(a, b, dir):
    generate("kotlin", a, dir / "a.kt", ["--package=twoformats"])
    generate("kotlin", b, dir / "b.kt", ["--package=twoformats", "--no-runtime"])
    kotlinc = shutil.which("kotlinc") or os.environ.get("KOTLINC") or "kotlinc"
    call([kotlinc, "-nowarn", "-d", dir / "out", dir / "a.kt", dir / "b.kt"])


def build_ada(a, b, dir):
    # each file is one package (--package-name) and they share the runtime, the package Bgn
    generate("ada", a, dir / "a.ada", ["--package-name=Format_A"])
    generate("ada", b, dir / "b.ada", ["--package-name=Format_B", "--no-runtime"])
    call(["gnatchop", "-gnat2022", "-q", "-w", "a.ada", "b.ada"], cwd=dir)
    (dir / "two.adb").write_text("with Format_A;\nwith Format_B;\nprocedure Two is\nbegin\n   null;\nend Two;\n")
    call(["gnatmake", "-q", "-gnat2022", "-gnatws", "two.adb"], cwd=dir)


def build_java(a, b, dir):
    # each file is one outer class (--class-name): the names inside it do not meet
    generate("java", a, dir / "A.java", ["--class-name=A"])
    generate("java", b, dir / "B.java", ["--class-name=B"])
    call(["javac", "-nowarn", "-encoding", "UTF-8", "-d", dir / "out", dir / "A.java", dir / "B.java"])


def build_csharp(a, b, dir):
    generate("csharp", a, dir / "A.cs", ["--class-name=A"])
    generate("csharp", b, dir / "B.cs", ["--class-name=B"])
    (dir / "Main.cs").write_text("static class Program { static void Main() {} }\n")
    (dir / "two.csproj").write_text(
        '<Project Sdk="Microsoft.NET.Sdk">\n  <PropertyGroup>\n    <OutputType>Exe</OutputType>\n'
        "    <TargetFramework>net8.0</TargetFramework>\n    <RollForward>LatestMajor</RollForward>\n"
        "    <Nullable>disable</Nullable>\n    <ImplicitUsings>disable</ImplicitUsings>\n"
        "    <NoWarn>$(NoWarn);CS0162;CS0164;CS0168;CS0169;CS0219;CS0414;CS0649;CS8981</NoWarn>\n"
        "  </PropertyGroup>\n</Project>\n"
    )
    env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1", DOTNET_CLI_UI_LANGUAGE="en",
               DOTNET_SKIP_FIRST_TIME_EXPERIENCE="1")
    call(["dotnet", "build", "-nologo", "-v", "quiet", "-o", dir / "bin", "-p:UseSharedCompilation=false",
          "--disable-build-servers"], cwd=dir, env=env)


def build_elixir(a, b, dir):
    # the modules of each file are in one with the name of the .bgn; a module that is defined twice
    # is a warning
    generate("elixir", a, dir / "a.ex")
    generate("elixir", b, dir / "b.ex")
    (dir / "out").mkdir()
    call(["elixirc", "--warnings-as-errors", "-o", dir / "out", dir / "a.ex", dir / "b.ex"])


LANGUAGES = {
    "ada": build_ada,
    "go": build_go,
    "cpp": build_cpp,
    "cpp-link": build_cpp_link,
    "cpp-namespace": build_cpp_namespace,
    "c": build_c,
    "c-versions": build_c_versions,
    "swift": build_swift,
    "dart": build_dart,
    "kotlin": build_kotlin,
    "java": build_java,
    "csharp": build_csharp,
    "elixir": build_elixir,
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("-l", "--languages", default=",".join(LANGUAGES), help="comma separated")
    all_pairs = list(dict.fromkeys([*PAIRS, *(name for more in MORE_PAIRS.values() for name in more)]))
    parser.add_argument("-p", "--pairs", default=",".join(all_pairs), help="comma separated")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    languages = [x for x in args.languages.split(",") if x]
    pairs = [x for x in args.pairs.split(",") if x]
    for name in languages:
        if name not in LANGUAGES:
            parser.error(f"unknown language {name}")
    for name in pairs:
        if name not in all_pairs:
            parser.error(f"unknown pair {name}")
    known = json.loads((HERE / "known.json").read_text())
    work = pl.Path(tempfile.mkdtemp(prefix="two_formats_"))
    unexpected = 0
    try:
        for lang in languages:
            sources = {**PAIRS, **MORE_PAIRS.get(lang, {})}
            for pair in (x for x in pairs if x in sources):
                key = f"{lang} {pair}"
                dir = work / lang / pair
                dir.mkdir(parents=True)
                try:
                    LANGUAGES[lang](*sources[pair], dir)
                    result, message = "OK", ""
                except BuildError as e:
                    result, message = "FAIL", str(e)
                except FileNotFoundError as e:
                    result, message = "FAIL", f"not found: {e.filename}"
                expected = known.get(key)
                if result == "OK" and expected is None:
                    note = ""
                elif result == "FAIL" and expected is not None and expected in message:
                    note = " (known)"
                elif result == "OK":
                    note = " (known failure is gone: remove it from known.json)"
                    unexpected += 1
                else:
                    note = " (new)" if expected is None else f" (known with another error: {expected})"
                    unexpected += 1
                print(f"{result:4} {key}{note}" + (f"\n     {message}" if message else ""), flush=True)
                if not args.keep:
                    shutil.rmtree(dir, ignore_errors=True)
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    print(f"{unexpected} not as known")
    return 1 if unexpected else 0


if __name__ == "__main__":
    sys.exit(main())
