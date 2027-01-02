#!/usr/bin/env python3
"""Compares the code that the generators make for different languages. See README.md."""
import argparse
import collections
import concurrent.futures
import copy
import hashlib
import json
import os
import pathlib as pl
import random
import re
import select
import shutil
import struct
import subprocess as sp
import sys
import tempfile
import time

sys.path.insert(0, str(pl.Path(__file__).resolve().parents[2] / "script"))
import ada_spec  # noqa: E402

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))  # ebmgen and ebm2*
NAST_TOOLS = os.environ.get("NAST_BIN_DIR", WORK_DIR.parent / "tool")  # as test/unictest_nast.json
DRIVERS = HERE / "drivers"
EXE = ".exe" if os.name == "nt" else ""

# ---------------------------------------------------------------- inputs


def read_input(path: pl.Path, is_hex: bool) -> bytes:
    if not is_hex:
        return path.read_bytes()
    text = "".join(line.split("#", 1)[0] for line in path.read_text().splitlines())
    return bytes.fromhex("".join(text.split()))


def mutations(seed: bytes, rng: random.Random, amount: int) -> list[bytes]:
    out = [seed]
    n = len(seed)
    # cut
    cuts = range(n) if n <= amount else sorted(rng.sample(range(n), amount))
    out += [seed[:c] for c in cuts]
    # change of one byte; the head has most of the lengths and the tags
    for i in range(amount * 3):
        if n == 0:
            break
        pos = i % n if i < amount else rng.randrange(n)
        old = seed[pos]
        new = rng.choice([0, 0xFF, old ^ 0x80, old ^ 1, (old + 1) & 0xFF, (old - 1) & 0xFF, rng.randrange(256)])
        out.append(seed[:pos] + bytes([new]) + seed[pos + 1 :])
    # change of the length
    for _ in range(amount // 2):
        pos, size = rng.randrange(n + 1), rng.randint(1, 4)
        out.append(seed[:pos] + rng.randbytes(size) + seed[pos:])
        out.append(seed[:pos] + seed[pos + size :])
    out.append(seed + rng.randbytes(1))
    out.append(seed + rng.randbytes(9))
    out.append(seed + seed)
    return out


def random_inputs(rng: random.Random, amount: int) -> list[bytes]:
    out = [b""]
    for i in range(amount):
        size = rng.randint(1, 8) if i % 2 else rng.randint(1, 48)
        if i % 3 == 0:
            out.append(rng.randbytes(size))
        else:  # small numbers pass more of the checks of lengths and tags
            out.append(bytes(rng.choice([0, 0, 1, 1, 2, 3, 4, 8, 0x80, 0xFF]) for _ in range(size)))
    return out


def make_cases(fmt: str, seeds: list[bytes], args) -> list[tuple[str, bytes]]:
    rng = random.Random(f"{args.seed}:{fmt}")
    data = []
    for s in seeds:
        data += mutations(s, rng, args.mutations)
    data += random_inputs(rng, args.random)
    return [(fmt, d) for d in dict.fromkeys(data) if len(d) <= args.max_size]


# ---------------------------------------------------------------- languages


class BuildError(Exception):
    pass


def call(cmd, cwd=None, env=None, timeout=300) -> bytes:
    p = sp.run([str(c) for c in cmd], cwd=cwd, env=env, capture_output=True, timeout=timeout)
    if p.returncode != 0:
        lines = (p.stderr or p.stdout).decode(errors="replace").strip().splitlines() or ["no output"]
        if lines[0].startswith("Traceback"):
            lines = lines[-3:]
        errors = [x for x in lines if re.search(r"error:|\.go:\d+:\d+:|^\S+: \S*[Ee]rror", x)]
        raise BuildError("\n  ".join((errors or lines)[:3])[:900])
    return p.stdout


class Language:
    """One generator. build() returns the command of each variant; `<cases> <start>` is added to it."""

    name = ""
    flags: list[str] = []
    reads_source = False  # build() gets the .bgn in place of the EBM
    finds_leaks = False  # whether AddressSanitizer reports memory that the driver's free did not reach
    # the driver finds a format by its name in the code, so the cases of this language name the formats so
    cases_by_code_name = False

    def prepare(self, work: pl.Path, args):
        self.args = args

    def generate(self, ebm: pl.Path, out: pl.Path, flags=None):
        out.write_bytes(call([TOOLS / f"ebm2{self.name}{EXE}", "-i", ebm, *(self.flags if flags is None else flags)]))

    def code_names(self, ebm: pl.Path, dir: pl.Path) -> dict[str, str]:
        """The name of each format in the code (type_names of the test info): the name in the .bgn, or
        another one (u30c7u30fcu30bf for データ, ADR 0044)."""
        info = dir / "names_info.json"
        call([TOOLS / f"ebm2{self.name}{EXE}", "-i", ebm, *self.flags, "--test-info", info])
        return json.loads(info.read_text(encoding="utf-8")).get("type_names", {})

    def build(self, ebm: pl.Path, dir: pl.Path, formats: list[str]) -> dict[str, list]:
        raise NotImplementedError


class Python(Language):
    name = "python"

    def build(self, ebm, dir, formats):
        # test_info.json has the names that the generator gave to the formats (the driver reads it)
        self.generate(ebm, dir / "generated.py", ["--test-info", dir / "test_info.json"])
        return {"python": [sys.executable, "-B", DRIVERS / "driver.py", dir / "generated.py"]}


class TypeScript(Language):
    name = "ts"

    def build(self, ebm, dir, formats):
        # test_info.json has the names that the generator gave to the formats (the driver reads it)
        self.generate(ebm, dir / "number.ts", ["--test-info", dir / "test_info.json"])
        self.generate(ebm, dir / "bigint.ts", ["--use-bigint"])
        node = ["node", "--no-warnings", "--max-old-space-size=1024", DRIVERS / "driver.ts"]
        return {"ts": [*node, dir / "number.ts"], "ts-bigint": [*node, dir / "bigint.ts"]}


class Go(Language):
    name = "go"
    flags = ["--package=main"]

    def prepare(self, work, args):
        self.args = args
        # the cache goes away with the work directory
        self.env = dict(os.environ, GOCACHE=str(work / "gocache"), GOPROXY="off", GOFLAGS="-mod=mod", GOMAXPROCS="2")

    def build(self, ebm, dir, formats):
        # test_info.json has the names of the fields that the .bgn does not name (the driver leaves them out)
        self.generate(ebm, dir / "generated.go", [*self.flags, "--test-info", dir / "test_info.json"])
        info = json.loads((dir / "test_info.json").read_text())
        return self.compile(dir, formats, "driver.go", "go", info.get("unnamed_fields", []), info.get("union_types", []), info.get("type_names", {}))

    def compile(self, dir, formats, driver, name, unnamed=(), unions=(), type_names={}):
        (dir / "go.mod").write_text("module cross\n\ngo 1.21\n")
        shutil.copy(DRIVERS / driver, dir / "driver.go")
        # the name of a format in the code (type_names: データ is Xデータ, ADR 0044)
        cases = "".join(f'\tcase {json.dumps(f, ensure_ascii=False)}:\n\t\treturn &{type_names.get(f, f)}{{}}\n' for f in formats)
        names = "".join(f"\t{json.dumps(n)}: true,\n" for n in unnamed)
        union_names = "".join(f"\t{json.dumps(n)}: true,\n" for n in unions)
        (dir / "formats.go").write_text(
            f"package main\n\nfunc newFormat(name string) format {{\n\tswitch name {{\n{cases}\t}}\n\treturn nil\n}}\n\n"
            f"var unnamedFields = map[string]bool{{\n{names}}}\n\n"
            f"var unionTypes = map[string]bool{{\n{union_names}}}\n",
            encoding="utf-8",
        )
        exe = dir / f"driver_go{EXE}"
        call(["go", "build", "-ldflags=-s -w", "-o", exe, "."], cwd=dir, env=self.env)
        return {f"{name}-std": [exe, "std"], f"{name}-slice": [exe, "slice"]}


class NastGo(Go):
    """nast2go, which reads the .bgn itself. A format that it refuses is left out."""

    name = "nast-go"
    reads_source = True

    def build(self, source, dir, formats):
        out = dir / "generated.go"
        call([self.args.nast_dir / f"nast2go{EXE}", "-i", source, "-o", out, "--package", "main"])
        made = generated_formats(out, r"^func \(t \*(\w+)\) DecodeSlice\(", formats)
        return self.compile(dir, list(made), "driver_nast.go", "nast-go", type_names=made) if made else {}


class NastTs(Language):
    name = "nast-ts"
    reads_source = True

    def build(self, source, dir, formats):
        made = []
        for out, flags in ((dir / "number.ts", []), (dir / "bigint.ts", ["--use-bigint"])):
            call([self.args.nast_dir / f"nast2ts{EXE}", "-i", source, "-o", out, *flags])
            made = generated_formats(out, r"^export function decode(\w+)\(", formats)
        # the names that nast2ts gave to the formats (the driver reads it)
        (dir / "test_info.json").write_text(json.dumps({"type_names": made}, ensure_ascii=False), encoding="utf-8")
        node = ["node", "--no-warnings", "--max-old-space-size=1024", DRIVERS / "driver_nast.ts"]
        return {"nast-ts": [*node, dir / "number.ts"], "nast-ts-bigint": [*node, dir / "bigint.ts"]} if made else {}


def generated_formats(out: pl.Path, pattern: str, formats: list[str]) -> dict[str, str]:
    """The formats that a nast generator wrote: the name in the .bgn -> the name in the code. A letter
    that is not ASCII is u<hex> there (データ is u30c7u30fcu30bf, U30c7u30fcu30bf in Go, ADR 0044)."""
    names = set(re.findall(pattern, out.read_text(encoding="utf-8"), re.M)) if out.exists() else set()
    made = {}
    for f in formats:
        letters = "".join(c if c.isascii() else f"u{ord(c):x}" for c in f)
        for name in (f, letters, letters[:1].upper() + letters[1:]):
            if name in names:
                made[f] = name
                break
    return made


class Cpp(Language):
    name = "cpp"

    def prepare(self, work, args):
        futils = pl.Path(json.loads((WORK_DIR / "build_config.json").read_text())["FUTILS_DIR"])
        futils = futils if futils.is_absolute() else WORK_DIR / futils
        include = next(p for p in (futils / "src/include", futils / "include") if p.is_dir())
        self.command = ["clang++", "-std=c++20", "-O0", "-w", "-D_GLIBCXX_ASSERTIONS", f"-I{include}"]
        if not args.no_asan:
            self.command.append("-fsanitize=address")
        self.pch = work / "pre.pch"
        pre = work / "pre.hpp"
        futils_headers = ["binary/flags.h", "binary/float.h", "view/iovec.h", "binary/number.h", "error/error.h"]
        pre.write_text("".join(f"#include <{h}>\n" for h in futils_headers) + f'#include "{DRIVERS / "driver.hpp"}"\n')
        call([*self.command, "-x", "c++-header", pre, "-o", self.pch])

    MEMBER = re.compile(r"^    (?!using |friend |static |return )([\w:][^()=;{}]*?)[ ](\w+)(?:\s*:\s*\d+)?(?:\s*=[^;]*|\{[^;]*\})?;$")

    def build(self, ebm, dir, formats):
        header = dir / "generated.hpp"
        # a .bgn may have a config.cpp.namespace of its own
        self.generate(ebm, header, [*self.flags, "--namespace=generated", "--test-info", dir / "test_info.json"])
        type_names = json.loads((dir / "test_info.json").read_text()).get("type_names", {})
        text = header.read_text()
        dumps = []
        for m in re.finditer(r"^struct (\w+) \{\n(.*?)^\};", text, re.M | re.S):
            members = [n for line in m[2].splitlines() if (x := self.MEMBER.match(line)) for n in [x[2]]]
            body = "".join(
                f'    cross::member("{n}", {str(bool(re.fullmatch(r"tmp[0-9]+", n))).lower()}, v.{n}, out);\n' for n in members
            )
            dumps.append((m[1], body))
        # dump_members is in the namespace of the types: the driver finds it by its argument
        main = ['#include "generated.hpp"\nnamespace generated {\n']
        main += [f"void dump_members(const {n}& v, std::string& out);\n" for n, _ in dumps]
        main += [f"void dump_members(const {n}& v, std::string& out) {{\n{b}}}\n" for n, b in dumps]
        main.append("}  // namespace generated\nstatic cross::Run find(const std::string& name) {\n")
        main += [f'    if (name == {json.dumps(f, ensure_ascii=False)}) {{\n        return cross::run<generated::{type_names.get(f, f)}>;\n    }}\n' for f in formats]
        main.append("    std::abort();\n}\nint main(int argc, char** argv) {\n    return cross::main(argc, argv, find);\n}\n")
        (dir / "main.cpp").write_text("".join(main), encoding="utf-8")
        exe = dir / f"driver_cpp{EXE}"
        call([*self.command, "-include-pch", self.pch, dir / "main.cpp", "-o", exe])
        return {"cpp": [exe]}


class Java(Language):
    name = "java"
    cases_by_code_name = True

    def build(self, ebm, dir, formats):
        # javac wants the file name of the public class
        self.generate(ebm, dir / "BgnGenerated.java")
        shutil.copy(DRIVERS / "Driver.java", dir / "Driver.java")
        call(["javac", "-nowarn", "-encoding", "UTF-8", "-d", dir, dir / "Driver.java", dir / "BgnGenerated.java"])
        # the driver runs every case in one JVM: a short start matters more than peak speed
        return {"java": ["java", "-XX:+UseSerialGC", "-XX:TieredStopAtLevel=1", "-Xss16m", "-cp", dir, "Driver"]}


class Ruby(Language):
    name = "ruby"

    def build(self, ebm, dir, formats):
        # test_info.json has the names that the generator gave to the formats (the driver reads it)
        self.generate(ebm, dir / "generated.rb", [*self.flags, "--test-info", dir / "test_info.json"])
        call(["ruby", "-c", dir / "generated.rb"])  # a syntax error is a problem of the build
        return {"ruby": ["ruby", DRIVERS / "driver.rb", dir / "generated.rb"]}


class Lua(Language):
    name = "lua"
    cases_by_code_name = True

    def prepare(self, work, args):
        # lua5.4 or lua on PATH, else the path in LUA (as src/ebmcg/ebm2lua/unictest.py)
        self.lua = shutil.which("lua5.4") or shutil.which("lua") or os.environ.get("LUA") or "lua"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.lua")
        # a syntax error is a problem of the build (the file only defines its tables when it runs)
        call([self.lua, dir / "generated.lua"])
        return {"lua": [self.lua, DRIVERS / "driver.lua", dir / "generated.lua"]}


class Php(Language):
    name = "php"

    def prepare(self, work, args):
        # php on PATH, else the path in PHP (as src/ebmcg/ebm2php/unictest.py)
        self.php = shutil.which("php") or os.environ.get("PHP") or "php"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.php", [*self.flags, "--test-info", dir / "test_info.json"])
        call([self.php, "-l", dir / "generated.php"])
        return {"php": [self.php, DRIVERS / "driver.php", dir / "generated.php"]}


class CSharp(Language):
    name = "csharp"
    cases_by_code_name = True
    project = """<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>net8.0</TargetFramework>
    <RollForward>LatestMajor</RollForward>
    <Nullable>disable</Nullable>
    <ImplicitUsings>disable</ImplicitUsings>
    <AssemblyName>driver</AssemblyName>
    <StartupObject>Driver</StartupObject>
    <NoWarn>$(NoWarn);CS0162;CS0164;CS0168;CS0169;CS0219;CS0414;CS0649;CS8981</NoWarn>
  </PropertyGroup>
</Project>
"""

    def prepare(self, work, args):
        self.env = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1", DOTNET_NOLOGO="1", DOTNET_CLI_UI_LANGUAGE="en",
                        DOTNET_SKIP_FIRST_TIME_EXPERIENCE="1")

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "BgnGenerated.cs")
        shutil.copy(DRIVERS / "Driver.cs", dir / "Driver.cs")
        (dir / "driver.csproj").write_text(self.project)
        # no build server: it would outlive the run and hold the work directory
        call(["dotnet", "build", "-nologo", "-v", "quiet", "-c", "Release", "-o", dir / "bin",
              "-p:UseSharedCompilation=false", "--disable-build-servers"], cwd=dir, env=self.env)
        return {"csharp": ["dotnet", dir / "bin" / "driver.dll"]}


# a name in the code: a letter that is not ASCII is kept by C, Swift and Nim (🎅 is not \w)
class C(Language):
    """C has no reflection: a dump function for each struct is written from the declarations of
    the generated header. A C union (the storage of the members of a union) is read through
    the getters (X_get_Y), which give a value, a pointer that is NULL, or an OPTIONAL_OF(T).
    A getter that needs a state argument cannot be called: its struct is marked UNREAD."""

    name = "c"
    finds_leaks = True
    SCALARS = {"bool", "char", "float", "double", "size_t", *(f"{s}int{n}_t" for s in ("", "u") for n in (8, 16, 32, 64))}
    MEMBER = re.compile(r"^    (?:const )?(.+?)\s*(\*?)([\w\u0080-\U0010ffff]+)(?:\s*:\s*\d+)?;$")

    def prepare(self, work, args):
        self.command = ["clang", "-std=gnu17", "-O0", "-w"]
        if not args.no_asan:
            self.command.append("-fsanitize=address")

    def parse(self, text, test_info):
        # the getters of fields; another X_get_Y is a method of the .bgn named get_Y, which C may
        # rename (get_option_delta is X_get_option_delta_ when a field option_delta has a getter)
        fields = {i.get("getter") for a in test_info.get("accessors", []) for i in a["items"]}
        # case_of_<f> is the tag of a union (docs/decisions/0069), unless a field of the .bgn has the name
        self.field_names = {i["name"] for a in test_info.get("accessors", []) for i in a["items"]}
        # the fields that the .bgn does not name: the storage of packed bit fields or of a union
        # (tmp12, or bits_dnssec_ok_z by the fields that it holds)
        self.unnamed = set(test_info.get("unnamed_fields", []))
        self.scalars = set(self.SCALARS) | set(re.findall(r"^enum ([\w\u0080-\U0010ffff]+) \{", text, re.M))
        self.structs = {m[1]: [(x[1] + x[2], x[3]) for line in m[2].splitlines() if (x := self.MEMBER.match(line))]
                        for m in re.finditer(r"^struct ([\w\u0080-\U0010ffff]+) \{\n(.*?)^\};", text, re.M | re.S)}
        # typedef struct { uint32_t tag; union { T v0; ... } value; } UnionN;  the tag gives the member
        self.tagged = {m[2]: re.findall(r"^        (.+?) (v\d+);$", m[1], re.M)
                       for m in re.finditer(r"^typedef struct \{\n    uint32_t tag;\n(.*?)^\} ([\w\u0080-\U0010ffff]+);", text, re.M | re.S)}
        self.unions = set(re.findall(r"^typedef union ([\w\u0080-\U0010ffff]+) \{", text, re.M))
        self.pointers = dict((n, t + "*") for t, n in re.findall(r"^typedef ([\w\u0080-\U0010ffff]+)\* ([\w\u0080-\U0010ffff]+);$", text, re.M))
        self.getters = collections.defaultdict(list)
        self.unread = set()
        for m in re.finditer(r"^(?:const )?(.+?) ([\w\u0080-\U0010ffff]+)_get_([\w\u0080-\U0010ffff]+)\(([\w\u0080-\U0010ffff]+)\* self(, [^)]*)?\);$", text, re.M):
            if m[2] != m[4]:
                continue
            if m[5]:
                self.unread.add(m[2])
            else:
                name = m[3] if f"{m[2]}_get_{m[3]}" in fields else "get_" + m[3]
                self.getters[m[2]].append((m[1].strip(), name, f"{m[2]}_get_{m[3]}"))

    def present(self, t, e):
        """(condition or None, type and expression of the value)"""
        t = self.pointers.get(t, t)
        if t.endswith("*"):
            return f"({e}) != NULL", (t[:-1].strip(), f"(*({e}))")
        if m := re.fullmatch(r"OPTIONAL_OF\((\w+)\)", t):
            return f"({e}).has_value", (m[1], f"({e}).value")
        return None, (t, e)

    def value(self, t, e, depth=0) -> str:
        k = f"k{depth}"
        t = self.pointers.get(t, t)
        if t in self.scalars:
            return f"CROSS_SCALAR({e});"
        if t.endswith("*"):
            return f'if ({e}) {{ {self.value(t[:-1].strip(), f"(*({e}))", depth + 1)} }} else {{ cross_sep(); cross_text("null"); }}'
        if m := re.fullmatch(r"ARRAY_OF\((\w+), (\d+)\)", t) or re.fullmatch(r"ArrayOf_(\w+)_(\d+)", t):
            return f'cross_open("["); for (size_t {k} = 0; {k} < {m[2]}; {k}++) {{ {self.value(m[1], f"({e})[{k}]", depth + 1)} }} cross_close("]");'
        # VectorOf_T names the element type VECTOR_OF(T) inside another VECTOR_OF
        if m := re.fullmatch(r"VECTOR_OF\((\w+)\)", t) or re.fullmatch(r"VectorOf_(\w+)", t):
            return (f'cross_open("["); for (size_t {k} = 0; {k} < ({e}).size; {k}++) {{ '
                    f'{self.value(m[1], f"({e}).data[{k}]", depth + 1)} }} cross_close("]");')
        if t.startswith("struct "):
            t = t[7:]
        if t in self.structs:
            return f'cross_open("{{"); cross_dump_{t}(&({e})); cross_close("}}");'
        if t in self.tagged:
            arms = "".join(f"case {i}: {{ {self.value(a, f'({e}).value.{v}', depth + 1)} break; }} "
                           for i, (a, v) in enumerate(self.tagged[t]))
            return f"switch (({e}).tag) {{ {arms}}}"
        return f'cross_sep(); cross_quote("unknown:{t}");'

    def member(self, key, t, e, depth=0) -> str:
        cond, (vt, ve) = self.present(t, e)
        body = f'cross_key("{key}"); {self.value(vt, ve, depth)}'
        return f"if ({cond}) {{ {body} }}" if cond else body

    def build(self, ebm, dir, formats):
        # parse() keeps what it found on the object, and the sources are built in parallel:
        # each build has its own copy (another source's structs gave "conflicting types")
        if not getattr(self, "is_copy", False):
            copied = copy.copy(self)
            copied.is_copy = True
            return copied.build(ebm, dir, formats)
        header = dir / "generated.h"
        self.generate(ebm, header, [*self.flags, "--test-info", dir / "test_info.json"])
        self.parse(header.read_text(), json.loads((dir / "test_info.json").read_text()))
        main = ['#include "generated.h"\n', f'#include "{DRIVERS / "driver_c.h"}"\n']
        main += [f"static void cross_dump_{n}(struct {n}* self);\n" for n in self.structs]
        for n, members in self.structs.items():
            body = []
            unread = n in self.unread
            for t, name in members:
                if name.startswith("case_of_") and name not in self.field_names:
                    continue
                bare = t[7:] if t.startswith("struct ") else t
                if name in self.unnamed or re.fullmatch(r"tmp\d+", name):
                    # the storage of packed bit fields or of a union: read through the getters
                    if bare in self.structs:
                        body.append(f"cross_dump_{bare}(&self->{name});")
                    elif bare.startswith(("ARRAY_OF(", "VECTOR_OF(")):
                        body.append(self.member(name, t, f"self->{name}"))
                    elif bare in self.unions:
                        # which member of a union holds the data is known only to the getters, and
                        # members without a name have no getter
                        unread = True
                    continue
                body.append(self.member(name, t, f"self->{name}"))
            for t, name, getter in self.getters.get(n, []):
                body.append(f"{{ {t} g = {getter}(self); {self.member('?' + name, t, 'g')} }}")
            if unread:
                body.append(f'cross_key("{UNREAD}"); cross_u64(1);')
            main.append(f"static void cross_dump_{n}(struct {n}* self) {{\n" + "".join(f"    {b}\n" for b in body) + "}\n")
        main += [f"CROSS_DEFINE_RUN({f})\n" for f in formats]
        main.append("static CrossRun cross_find(const char* name) {\n")
        main += [f'    if (strcmp(name, "{f}") == 0) {{\n        return cross_run_{f};\n    }}\n' for f in formats]
        main.append("    abort();\n}\n")
        (dir / "main.c").write_text("".join(main))
        exe = dir / f"driver_c{EXE}"
        call([*self.command, f"-I{dir}", dir / "main.c", "-o", exe])
        return {"c": [exe]}


class Swift(Language):
    """Swift cannot find a class by its name, and Mirror does not see a computed property: the
    table of the formats and the getter properties of each class (formats.swift) are written
    from the declarations of the generated file."""

    name = "swift"
    CLASS = re.compile(r"^public final class ([\w\u0080-\U0010ffff]+) \{\n(.*?)^\}$", re.M | re.S)
    GETTER = re.compile(r"^    public var ([\w\u0080-\U0010ffff]+): .*\{\n        get throws \{$", re.M)

    def prepare(self, work, args):
        # swiftc on PATH, else the path in SWIFTC (as src/ebmcg/ebm2swift/unictest.py)
        self.swiftc = shutil.which("swiftc") or os.environ.get("SWIFTC") or "swiftc"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.swift")
        names = self.code_names(ebm, dir)
        classes = {m[1]: m[2] for m in self.CLASS.finditer((dir / "generated.swift").read_text())}
        lines = ["let crossFormats: [String: CrossFormat] = ["]
        for f in formats:
            # a format inside another one is a class of the file; a word of Swift has `_` after it
            name = next((c for c in (names.get(f), f.split(".")[-1], f.split(".")[-1] + "_") if c in classes), None)
            if name is None or "public static func decode(" not in classes[name]:
                continue
            lines.append(f'    "{f}": CrossFormat(decode: {{ d in let (v, n) = try {name}.decode(d); return (v, n, {{ try v.encode() }}) }}),')
        lines.append("]")
        for name, body in classes.items():
            getters = self.GETTER.findall(body)
            items = ", ".join(f'("{g}", (try? self.{g}) as Any?)' for g in getters)
            lines.append(f"extension {name}: CrossGetters {{ func crossGetters() -> [(String, Any?)] {{ [{items}] }} }}")
        (dir / "formats.swift").write_text("\n".join(lines) + "\n")
        shutil.copy(DRIVERS / "driver.swift", dir / "main.swift")
        exe = dir / f"driver_swift{EXE}"
        call([self.swiftc, "-Onone", "-suppress-warnings", "-module-cache-path", dir / "module_cache", "-o", exe,
              dir / "main.swift", dir / "formats.swift", dir / "generated.swift"])
        shutil.rmtree(dir / "module_cache", ignore_errors=True)
        return {"swift": [exe]}


class Nim(Language):
    """Nim finds no type by its name: the table of the formats and the getters of each object
    (formats.nim) are written from the declarations of the generated file."""

    name = "nim"
    DECODE = re.compile(r"^proc decode\*\(T: typedesc\[([\w\u0080-\U0010ffff]+)\], data: openArray\[byte\], pos: int = 0\): \(", re.M)
    GETTER = re.compile(r"^proc (`?[\w\u0080-\U0010ffff]+`?)\*\(self: ([\w\u0080-\U0010ffff]+)\): (.+)$", re.M)

    def prepare(self, work, args):
        self.args = args
        # nim on PATH, else the path in NIM (as src/ebmcg/ebm2nim/unictest.py)
        self.nim = shutil.which("nim") or os.environ.get("NIM") or "nim"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.nim")
        text = (dir / "generated.nim").read_text()
        decodable = set(self.DECODE.findall(text))
        # ebm2nim adds X to a name that is a word of its own code (len is lenX), and x to one that ends
        # in _ (class_ is class_x): the name of the .bgn is the one that is in the EBM
        names = ebm.read_bytes()
        renamed = sorted({w for w in re.findall(r"\b(\w+(?:X|_x))\b", text) if w[:-1].encode() in names and w.encode() not in names})
        getters: dict[str, list[str]] = {}
        for name, type_, ret in self.GETTER.findall(text):
            if name in ("encode", "decode") or name.endswith("Var") or ret.endswith("="):
                continue
            getters.setdefault(type_, []).append(name)
        quoted = ", ".join(f'"{n}"' for n in renamed)
        (dir / "renamed.nim").write_text(f"const crossRenamed*: seq[string] = @[{quoted}]\n")
        lines = []
        for type_, names in getters.items():
            lines.append(f"proc crossGetters(v: {type_}, res: var seq[(string, string)]) =")
            for g in names:
                # a getter of a field that is there already does not count (canonical): it is not
                # dumped, which would double the text at each level of a recursive format
                lines.append(f'  if not crossHas(res, "{g.strip("`")}"):')
                lines.append("   try:")
                lines.append(f"    let g = v.{g}")
                lines.append("    when typeof(g) is Option:")
                lines.append(f'      if g.isSome: res.add(("?{g.strip("`")}", crossDump(g.get)))')
                lines.append("    elif typeof(g) is ref:")
                lines.append(f'      if g != nil: res.add(("?{g.strip("`")}", crossDump(g)))')
                lines.append("    else:")
                lines.append(f'      res.add(("?{g.strip("`")}", crossDump(g)))')
                lines.append("   except CatchableError: discard")
        found = {}
        names = self.code_names(ebm, dir)
        for f in formats:
            name = f.split(".")[-1]
            name = f"{name}X" if f"{name}X" in renamed else name
            name = next((c for c in (names.get(f), name) if c in decodable), name)
            if name in decodable:
                found[f] = name
        for f, name in found.items():
            lines.append(f"var crossReuse_{name}: {name}")
        lines.append("proc crossFind(name: string, data: seq[byte], reuse: bool): seq[(string, string)] =")
        lines.append("  case name")
        for f, name in found.items():
            lines.append(f'  of "{f}": crossRun[{name}](data, crossReuse_{name}, reuse)')
        lines.append('  else: @[("s", crossJson("decode")), ("e", crossJson("no format " & name)), ("c", "true")]')
        (dir / "formats.nim").write_text("\n".join(lines) + "\n")
        shutil.copy(DRIVERS / "driver.nim", dir / "driver.nim")
        exe = dir / f"driver_nim{EXE}"
        call([self.nim, "c", "--hints:off", "--warnings:off", f"--nimcache:{dir / 'nimcache'}", f"-o:{exe}", dir / "driver.nim"])
        shutil.rmtree(dir / "nimcache", ignore_errors=True)
        return {"nim": [exe]}


class Odin(Language):
    """Odin finds no procedure by its name: the table of the formats and the getters of each struct
    (formats.odin) are written from the declarations of the generated file."""

    name = "odin"
    flags = ["--package-name", "generated"]
    finds_leaks = True  # the driver counts what is not freed
    DECODE = re.compile(r"^decode_(\w+) :: proc\(data: \[\]u8, allocator := context\.allocator\)", re.M)
    # a getter gives Maybe(T) or ^T; a fn of the .bgn without arguments may change self
    GETTER = re.compile(r"^(\w+) :: proc\(self: \^(\w+)\) -> \(bgn_value: (Maybe\(|\^).*?(, bgn_err: Error)?\) \{$", re.M)

    def prepare(self, work, args):
        self.args = args
        # odin on PATH, else the path in ODIN (as src/ebmcg/ebm2odin/unictest.py)
        self.odin = shutil.which("odin") or os.environ.get("ODIN") or "odin"

    def build(self, ebm, dir, formats):
        (dir / "generated").mkdir()
        # the driver has to know the type of a field that holds the whole input
        self.generate(ebm, dir / "generated" / "generated.odin")
        info = dir / "test_info.json"
        call([TOOLS / f"ebm2odin{EXE}", "-i", ebm, "--test-info", info])
        # the formats with another name in Odin (Error is a type of the runtime)
        type_names = json.loads(info.read_text()).get("type_names", {})
        path = dir / "generated" / "generated.odin"
        text = path.read_text()
        path.write_text(text.replace("@(private)\nBgn_Reader ::", "Bgn_Reader ::"))
        decodable = set(self.DECODE.findall(text))
        getters: dict[str, list[tuple[str, str, str]]] = {}
        for proc, type_, kind, fails in self.GETTER.findall(text):
            if not proc.endswith("_ref"):
                getters.setdefault(type_, []).append((proc, kind, fails))
        lines = ["package main", 'import target "./generated"',
                 "cross_getters :: proc(id: typeid, p: rawptr, res: ^[dynamic]Member) {", "\tswitch id {"]
        for type_, procs in getters.items():
            lines += [f"\tcase target.{type_}:", f"\t\tv := (^target.{type_})(p)"]
            for proc, kind, fails in procs:
                name = proc.removeprefix(type_ + "_")
                lines.append(f"\t\tif g{', err' if fails else ''} := target.{proc}(v); {'err == nil && ' if fails else ''}g != nil {{")
                lines.append(f'\t\t\tcross_add(res, "?{name}", {"g" if kind == "^" else "g.?"})')
                lines.append("\t\t}")
        lines += ["\t}", "}", "cross_find :: proc(name: string, data: []u8, res: ^[dynamic]Member) {", "\tswitch name {"]
        for f in formats:
            name = type_names.get(f, f.split(".")[-1])
            if name in decodable:
                lines += [f'\tcase "{f}":', f"\t\tcross_run(target.{name}, data, res, target.decode_{name}, target.encode_{name}, target.destroy_{name})"]
        lines += ["\tcase:", '\t\tappend(res, Member{"s", `"decode"`}, Member{"e", `"no such format"`}, Member{"c", "true"})', "\t}", "}"]
        (dir / "formats.odin").write_text("\n".join(lines) + "\n")
        shutil.copy(DRIVERS / "driver.odin", dir / "driver.odin")
        exe = dir / f"driver_odin{EXE}"
        call([self.odin, "build", dir, f"-out:{exe}"])
        return {"odin": [exe]}


class D(Language):
    """The driver finds the fields and the getters when it is compiled; formats.d has the formats."""

    name = "d"

    def prepare(self, work, args):
        self.args = args
        # ldc2 on PATH, else the path in LDC2 (as src/ebmcg/ebm2d/unictest.py)
        self.ldc2 = shutil.which("ldc2") or os.environ.get("LDC2") or "ldc2"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.d")
        info = dir / "test_info.json"
        call([TOOLS / f"ebm2d{EXE}", "-i", ebm, "--test-info", info])
        # the formats with another name in D
        type_names = json.loads(info.read_text()).get("type_names", {})
        decodable = set(re.findall(r"^    static (\w+) decodeNext\(", (dir / "generated.d").read_text(), re.M))
        names = [(f, type_names.get(f, f.split(".")[-1])) for f in formats]
        table = ", ".join(f'["{f}", "{n}"]' for f, n in names if n in decodable)
        (dir / "formats.d").write_text(f"module formats;\nenum string[2][] crossFormats = [{table}];\n")
        shutil.copy(DRIVERS / "driver.d", dir / "driver.d")
        exe = dir / f"driver_d{EXE}"
        call([self.ldc2, f"-of={exe}", f"-od={dir / 'obj'}", dir / "driver.d", dir / "generated.d", dir / "formats.d"])
        shutil.rmtree(dir / "obj", ignore_errors=True)
        return {"d": [exe]}


class Kotlin(Language):
    """The JVM keeps a UByte as a byte, and Java reflection does not see the type of Kotlin: the
    table of the formats, the members of each class and the enums (formats.kt) are written from
    the declarations of the generated file."""

    name = "kotlin"
    CLASS = re.compile(r"^class (\w+) \{\n(.*?)^\}$", re.M | re.S)
    FIELD = re.compile(r"^    var (\w+): ", re.M)
    GETTER = re.compile(r"^    val (\w+): .*\n        get\(\) \{$", re.M)
    ENUM = re.compile(r"^value class (\w+)\(val value: \w+\)", re.M)
    DECODE = "fun decode(data: ByteArray, offset: Int = 0): "

    def prepare(self, work, args):
        # kotlinc on PATH, else the path in KOTLINC (as src/ebmcg/ebm2kotlin/unictest.py)
        self.kotlinc = shutil.which("kotlinc") or os.environ.get("KOTLINC") or "kotlinc"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.kt")
        names = self.code_names(ebm, dir)
        text = (dir / "generated.kt").read_text()
        classes = {m[1]: m[2] for m in self.CLASS.finditer(text)}
        lines = ["val crossFormats: Map<String, (ByteArray) -> CrossDecoded> = mapOf("]
        for f in formats:
            # a format inside another one is a class of the file; a word of Kotlin has `_` after it
            name = next((c for c in (names.get(f), f.split(".")[-1], f.split(".")[-1] + "_") if c in classes), None)
            if name is None or self.DECODE not in classes[name]:
                continue
            lines.append(f'    "{f}" to {{ d -> val (v, n) = {name}.decode(d); CrossDecoded(v, n, {{ v.encode() }}) }},')
        lines.append(")")
        lines.append("fun crossMembers(v: Any): List<Pair<String, Any?>>? = when (v) {")
        for name, body in classes.items():
            items = [f'Pair("{f}", v.{f})' for f in self.FIELD.findall(body)]
            items += [f'Pair("?{g}", crossTry {{ v.{g} }})' for g in self.GETTER.findall(body)]
            lines.append(f"    is {name} -> listOf<Pair<String, Any?>>({', '.join(items)})")
        lines.append("    else -> null")
        lines.append("}")
        lines.append("fun crossEnum(v: Any): Any? = when (v) {")
        for name in self.ENUM.findall(text):
            lines.append(f"    is {name} -> v.value")
        lines.append("    else -> null")
        lines.append("}")
        (dir / "formats.kt").write_text("\n".join(lines) + "\n")
        shutil.copy(DRIVERS / "driver.kt", dir / "driver.kt")
        jar = dir / "driver_kotlin.jar"
        call([self.kotlinc, "-nowarn", "-include-runtime", "-d", jar, dir / "driver.kt", dir / "formats.kt", dir / "generated.kt"])
        # the driver runs every case in one JVM: a short start matters more than peak speed
        return {"kotlin": ["java", "-XX:+UseSerialGC", "-XX:TieredStopAtLevel=1", "-Xss16m", "-jar", jar]}


class Dart(Language):
    """A native program of Dart has no reflection: the table of the formats and the members of
    each class (formats.dart) are written from the declarations of the generated file. The
    generated file is a part of the library of the driver, which reads the private members."""

    name = "dart"
    CLASS = re.compile(r"^class (\w+) \{\n(.*?)^\}$", re.M | re.S)
    FIELD = re.compile(r"^    (?!return\b|static\b|final\b)[\w<>?][\w<>?, ]*? (\w+)(?: = .*)?;$", re.M)
    GETTER = re.compile(r"^    .+ get (\w+) \{$", re.M)
    DECODE = "static ({name}, int) decode(Uint8List data, [int offset = 0]) {{"

    def prepare(self, work, args):
        # dart on PATH, else the path in DART (as src/ebmcg/ebm2dart/unictest.py)
        self.dart = shutil.which("dart") or os.environ.get("DART") or "dart"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.dart")
        names = self.code_names(ebm, dir)
        text = (dir / "generated.dart").read_text()
        # a part has no import: the driver imports dart:typed_data
        text = "part of 'main.dart';\n" + re.sub(r"^import .*;$", "", text, flags=re.M)
        (dir / "generated.dart").write_text(text)
        classes = {m[1]: m[2] for m in self.CLASS.finditer(text)}
        lines = ["part of 'main.dart';", "final Map<String, CrossDecoded Function(Uint8List)> crossFormats = {"]
        for f in formats:
            # a format inside another one is a class of the file; a word of Dart has `_` after it
            name = next((c for c in (names.get(f), f.split(".")[-1], f.split(".")[-1] + "_") if c in classes), None)
            if name is None or self.DECODE.format(name=name) not in classes[name]:
                continue
            lines.append(f"  '{f}': (d) {{ final (v, n) = {name}.decode(d); return CrossDecoded(v, n, () => v.encode()); }},")
        lines.append("};")
        lines.append("List<(String, Object?)>? crossMembers(Object v) {")
        for name, body in classes.items():
            items = [f"('{f}', v.{f})" for f in self.FIELD.findall(body)]
            items += [f"('?{g}', crossTry(() => v.{g}))" for g in self.GETTER.findall(body)]
            lines.append(f"  if (v is {name}) return [{', '.join(items)}];")
        lines.append("  return null;")
        lines.append("}")
        (dir / "formats.dart").write_text("\n".join(lines) + "\n")
        shutil.copy(DRIVERS / "driver.dart", dir / "main.dart")
        exe = dir / f"driver_dart{EXE}"
        call([self.dart, "--suppress-analytics", "compile", "exe", "-o", exe, dir / "main.dart"])
        return {"dart": [exe]}


class Elixir(Language):
    """The compiled modules have their types, from which the driver takes the enum of a field."""

    name = "elixir"

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.ex", [*self.flags, "--number-unnamed-fields", "--test-info", dir / "elixir_info.json"])
        beams = dir / "elixir_beams"
        beams.mkdir(exist_ok=True)
        call(["elixirc", "--warnings-as-errors", "-o", beams, dir / "generated.ex"])
        return {"elixir": ["elixir", "--erl", "+S 2:2", "-pa", beams, DRIVERS / "driver.exs", dir / "elixir_info.json"]}


class Ada(Language):
    """Ada has no reflection: the package Formats, with a dump procedure for each type, is written
    from the declarations of the generated package. A name that Ada refused has `_2` after it.
    A field without a name is `Unnamed`; the option gives it the id that the others show. A getter
    that needs a state argument is not called: the members of a union are read from it, too."""

    name = "ada"
    RESERVED = {"abort", "abs", "abstract", "accept", "access", "aliased", "all", "and", "array", "at", "begin", "body", "case",
                "constant", "declare", "delay", "delta", "digits", "do", "else", "elsif", "end", "entry", "exception", "exit", "for",
                "function", "generic", "goto", "if", "in", "interface", "is", "limited", "loop", "mod", "new", "not", "null", "of",
                "or", "others", "out", "overriding", "package", "parallel", "pragma", "private", "procedure", "protected", "raise",
                "range", "record", "rem", "renames", "requeue", "return", "reverse", "select", "separate", "some", "subtype",
                "synchronized", "tagged", "task", "terminate", "then", "type", "until", "use", "when", "while", "with", "xor",
                "bgn", "ada", "standard", "boolean", "true", "false", "natural", "positive", "integer", "string",
                "constraint_error", "program_error", "storage_error"}

    def plain(self, name):
        base = name.removesuffix("_2")
        return base if base.lower() in self.RESERVED else name

    def value(self, t, e, depth=0):
        """The statements that dump the expression e of the type t"""
        t = self.spec.bare(t)
        i = f"I{depth}"
        if t in self.spec.records:
            return f"Dump_{t} ({e});"
        if t in self.spec.enums or re.fullmatch(r"Bgn\.[UI]\d+", t):
            return f"Cross.Text ({e}'Image);" if re.fullmatch(r"\w[\w.]*", e) else f"declare X : constant {self.spec.qualified(t)} := {e}; begin Cross.Text (X'Image); end;"
        if t.startswith("Bgn.F"):
            return f"Cross.Real (Bgn.F64 ({e}));"
        if t == "Boolean":
            return f"Cross.Flag ({e});"
        if t in self.spec.arrays:
            return f"Cross.Open ('['); for {i} of {self.spec.qualified(t)}'({e}) loop {self.value(self.spec.arrays[t], i, depth + 1)} end loop; Cross.Close (']');"
        if t in self.spec.vectors:
            p = self.spec.vector_package(t)
            element = self.value(self.spec.vectors[t], f"X{depth}", depth + 1)
            return (f"declare V{depth} : constant {self.spec.qualified(t)} := {e}; begin Cross.Open ('['); for {i} in 1 .. {p}.Length (V{depth}) loop "
                    f"declare X{depth} : constant {self.spec.qualified(self.spec.vectors[t])} := {p}.Element (V{depth}, {i} - 1); begin {element} end; end loop; Cross.Close (']'); end;")
        if t in self.spec.unions:
            # a value of one of several types: the arm that is there
            arms = " ".join(f"when {n} => {self.value(at, f'U{depth}.{a}', depth + 1)}" for n, (a, at) in enumerate(self.spec.unions[t], 1))
            return f"declare U{depth} : constant {self.spec.qualified(t)} := {e}; begin case U{depth}.Kind is {arms} when others => Cross.Text (\"null\"); end case; end;"
        return f'Cross.Quote ("unknown:{t}");'

    def members(self, record, place, owner, depth=0):
        """The components of a record; those of the arm of a union are of the format"""
        lines = []
        for name, t in self.spec.records[record]:
            t = self.spec.bare(t)
            if t in self.spec.unions:
                arms = []
                for n, (arm, at) in enumerate(self.spec.unions[t], 1):
                    inner = self.members(self.spec.bare(at), f"{place}.{name}.{arm}", owner, depth + 1)
                    arms.append(f"when {n} => {inner or 'null;'}")
                lines.append(f"case {place}.{name}.Kind is {' '.join(arms)} when others => null; end case;")
            elif t.endswith("_Vectors.Box"):
                # one value of a format that has values of itself
                p = self.spec.vector_package(t)
                element = self.spec.vectors[t]
                lines.append(f'if {p}.Length ({place}.{name}) = 1 then Cross.Key ("{self.plain(name)}"); {self.value(element, f"{p}.Element ({place}.{name}, 0)", depth)} end if;')
            else:
                lines.append(f'Cross.Key ("{self.plain(name)}"); {self.value(t, f"{place}.{name}", depth)}')
        return " ".join(lines)

    def build(self, ebm, dir, formats):
        self.generate(ebm, dir / "generated.ada", ["--package-name=Format", "--number-unnamed-fields"])
        self.spec = ada_spec.Spec((dir / "generated.ada").read_text())
        names = {f: self.find(f) for f in formats}
        specs = [f"   procedure Dump_{r} (V : {self.spec.qualified(r)});" for r in self.spec.records]
        bodies = []
        for r in self.spec.records:
            lines = [self.members(r, "V", r)]
            for g, t, optional in self.spec.getters[r]:
                dump = f'Cross.Key ("?{self.plain(g)}"); {self.value(t, f"Format.Get_{g} (V)")}'
                lines.append(f"if Format.Has_{g} (V) then {dump} end if;" if optional else dump)
            bodies += [f"   procedure Dump_{r} (V : {self.spec.qualified(r)}) is", "   begin", "      Cross.Open ('{');", *(f"      {x}" for x in lines if x),
                       "      Cross.Close ('}');", f"   end Dump_{r};"]
        run = []
        for f, name in names.items():
            if name is None:
                continue
            run.append(f"""      if Name = "{f}" then
         declare
            Fresh  : Format.{name};
            Output : Bgn.Byte_Vector;
            procedure Run_It (Object : in out Format.{name}) is
            begin
               Format.Decode (Object, Data, Input, St);
               if not St.Ok then
                  Cross.Finish ("decode", Bgn.Image (St), False);
                  return;
               end if;
               Cross.Decoded (Input.Pos);
               Dump_{name} (Object);
               Cross.End_Of_Value;
               Phase := Ada.Strings.Unbounded.To_Unbounded_String ("encode");
               Format.Encode (Object, Output, St);
               if St.Ok then
                  Cross.Encoded (Bgn.Byte_Vectors.To_Bytes (Output));
               else
                  Cross.Finish ("encode", Bgn.Image (St), False);
               end if;
            end Run_It;
         begin
            if Reuse then
               Run_It (Kept_{name});
            else
               Run_It (Fresh);
            end if;
            return;
         end;
      end if;""")
        kept = [f"   Kept_{n} : Format.{n};" for n in dict.fromkeys(n for n in names.values() if n)]
        (dir / "formats.ads").write_text("\n".join([
            "with Ada.Strings.Unbounded;", "with Bgn;", "package Formats is",
            "   procedure Run (Name : String; Data : Bgn.Bytes; Reuse : Boolean; Phase : in out Ada.Strings.Unbounded.Unbounded_String);",
            "end Formats;", ""]))
        (dir / "formats.adb").write_text("\n".join([
            "with Cross;", "with Format;", "package body Formats is",
            "   use type Bgn.U8, Bgn.U16, Bgn.U32, Bgn.U64, Bgn.I8, Bgn.I16, Bgn.I32, Bgn.I64;", *kept, *specs, *bodies,
            "   procedure Run (Name : String; Data : Bgn.Bytes; Reuse : Boolean; Phase : in out Ada.Strings.Unbounded.Unbounded_String) is",
            "      Input : Bgn.Cursor := Bgn.Start (Data);", "      St : Bgn.Status;", "   begin", *run,
            '      Cross.Finish ("refused", "no format " & Name, True);', "   end Run;", "end Formats;", ""]))
        for name in ("cross.ads", "cross.adb"):
            shutil.copy(DRIVERS / name, dir / name)
        shutil.copy(DRIVERS / "driver.adb", dir / "main.adb")
        call(["gnatchop", "-gnat2022", "-q", "-w", "generated.ada"], cwd=dir)
        # -gnata: a precondition of the runtime that does not hold is a crash
        call(["gnatmake", "-q", "-gnat2022", "-gnata", "-gnatws", "-fstack-check", "main.adb"], cwd=dir)
        return {"ada": [dir / f"main{EXE}"]}

    def find(self, format):
        wanted = format.split(".")[-1].replace("_", "").lower()
        same = [n for n in self.spec.codecs if n.replace("_", "").lower() in (wanted, wanted + "2")]
        return min(same, key=len, default=None)


LANGUAGES = {c.name: c for c in (Go, Python, TypeScript, Cpp, Java, Ruby, Lua, Php, CSharp, C, Swift, Kotlin, Dart, Elixir, Ada, Nim, Odin, D, NastGo, NastTs)}
# run when -l is not given; the others are chosen with -l
DEFAULT_LANGUAGES = ["go", "python", "ts", "cpp"]

# ---------------------------------------------------------------- run


REUSED = "+reuse"


def no_core():
    import resource

    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def run_variant(command, cases: pl.Path, count: int, args, reuse=False, leaks: list | None = None,
                problems: list | None = None) -> list[dict]:
    """Runs all cases in one process; after a death or a hang, goes on from the next case.
    With `leaks`, the memory that a program did not free when it ends is reported there.
    A program that writes more than --max-output MB for the cases is stopped, and the rest are
    not run: that is a problem (in `problems`), not a difference."""
    results: list[dict] = []
    written = 0
    env = dict(os.environ, GOMEMLIMIT="1GiB", GOTRACEBACK="none", GOMAXPROCS="2",
               ASAN_OPTIONS="allocator_may_return_null=0:max_allocation_size_mb=512:"
               f"detect_leaks={int(leaks is not None)}")
    if reuse:
        env["EBM_CROSS_REUSE"] = "1"
    restarts = 0
    while len(results) < count:
        if restarts > args.max_restarts:
            results += [{"s": "not run"}] * (count - len(results))
            break
        with tempfile.TemporaryFile() as err:
            before = len(results)
            p = sp.Popen([str(c) for c in command] + [str(cases), str(len(results))], stdout=sp.PIPE, stderr=err,
                         env=env, preexec_fn=no_core if os.name != "nt" else None)
            rest, hang = b"", False
            deadline = time.monotonic() + args.timeout + 10  # start of the process
            while True:
                ready, _, _ = select.select([p.stdout], [], [], max(0, deadline - time.monotonic()))
                if not ready:
                    hang = True
                    p.kill()
                    break
                chunk = os.read(p.stdout.fileno(), 1 << 20)
                if not chunk:
                    break
                written += len(chunk)
                if written > args.max_output << 20:
                    p.kill()
                    p.stdout.close()
                    p.wait()
                    if problems is not None:
                        problems.append(f"stopped: more than {args.max_output} MB of output, at case {len(results) + (rest + chunk).count(b'\n')}")
                    return results + [{"s": "not run"}] * (count - len(results))
                deadline = time.monotonic() + args.timeout
                *lines, rest = (rest + chunk).split(b"\n")
                results += [json.loads(line) for line in lines]
            p.stdout.close()
            p.wait()
            if leaks is not None and len(results) >= count and p.returncode != 0:
                err.seek(0)
                text = err.read().decode(errors="replace")
                m = re.search(r"leak of.*?(?=\n\n|\Z)", text, re.S)
                frames = re.findall(r"#\d+ \S+ in (\S+)", m[0]) if m else []
                leaks.append(f"exit {p.returncode}: " + (f"not freed, allocated in {' < '.join(frames[1:5])}" if m else text[-300:]))
            if len(results) < count:
                err.seek(0)
                text = err.read().decode(errors="replace").strip()
                m = re.search(r".*(?:ERROR: AddressSanitizer|Assertion|fatal error|Error).*", text)
                reason = "timeout" if hang else f"exit {p.returncode}: {(m[0] if m else text[-300:]).strip()[:300]}"
                if before == len(results) and not hang:
                    # with no case left to run, only a program that cannot start fails
                    call([*command, cases, count], env=env, timeout=60)
                results.append({"s": "timeout" if hang else "died", "c": True, "e": reason})
                restarts += 1
    return results


# ---------------------------------------------------------------- comparison


def as_float(x):
    return "f:" + struct.pack(">d", float(x)).hex()


UNNAMED = re.compile(r"#\d+")


def letters_key(k: str) -> str:
    """A name with letters that are not ASCII in one form (ADR 0044): each such letter as u<hex>, the
    form of the languages that do not take them, and without the X that Go puts before a public name
    that starts with a letter without a capital (X種類値 is u7a2eu985eu5024)."""
    if k.isascii():
        return k
    if len(k) > 1 and k[0] == "X" and not k[1].isascii():
        k = k[1:]
    return "".join(c if c.isascii() else f"u{ord(c):x}" for c in k)



def canonical(v, padded=frozenset(), unnamed_soft=False):
    """Names without case and '_' ; anonymous fields by the id that all generators share.
    The zeros at the end of a field of `padded` do not count. With `unnamed_soft`, an unnamed
    field that is only on one side is not a difference (nast gives no value for them)."""
    if isinstance(v, dict):
        out = {}
        for k, x in v.items():
            soft = k.startswith("?")
            k = k.lstrip("?")
            # ebm2lua: _tmpN; ebm2ada: Unnamed_Field_N; a field without a name is unnamed<k> (ADR 0083)
            k = re.sub(r"^_?(?:tmp|field|Unnamed_Field_|unnamed)(\d+)_*$", r"#\1", k)
            k = re.sub(r"_ebm$", "", k)  # added to a name that is a keyword of the language
            k = letters_key(k).replace("_", "").lower()
            if soft and k in out and not isinstance(out[k], Soft):
                continue
            x = canonical(x, padded, unnamed_soft)
            soft = soft or (unnamed_soft and UNNAMED.fullmatch(k) is not None)
            if k in padded and isinstance(x, list):
                while x and x[-1] == 0:
                    x.pop()
            out[k] = Soft(x) if soft else x
        return out
    if isinstance(v, list):
        return [canonical(x, padded, unnamed_soft) for x in v]
    if isinstance(v, str) and v.startswith("i64:"):
        return Signed64(int(v[4:]))
    return v


class Soft:
    def __init__(self, v):
        self.v = v


class Signed64:
    """A negative 64 bit integer of a language without u64 (Java), which may be an i64 or a
    u64: equal to itself and to itself + 2^64, the u64 with the same bits."""

    def __init__(self, v):
        self.v = v

    def __str__(self):
        return f"{self.v} (i64)"


UNREAD = "#unread"


def first_difference(a, b, path="", notes=None) -> str | None:
    """`notes` gets the rules that made two values equal: a Signed64 that equals a u64, and a
    member that is not on a side whose object has UNREAD (a driver that could not read it)."""
    if isinstance(a, Soft) or isinstance(b, Soft):
        a, b = (x.v if isinstance(x, Soft) else x for x in (a, b))
    if isinstance(a, Signed64) or isinstance(b, Signed64):
        x, y = (a, b) if isinstance(a, Signed64) else (b, a)
        if isinstance(y, Signed64):
            return None if x.v == y.v else f"{path}: {a} and {b}"
        if isinstance(y, int) and y == x.v:  # an i64
            return None
        if isinstance(y, int) and y == x.v + 2**64:
            if notes is not None:
                notes.append("i64 taken as u64")
            return None
        return f"{path}: {str(a)[:60]} and {str(b)[:60]}"
    if isinstance(a, dict) and isinstance(b, dict):
        for k in [*a, *(k for k in b if k not in a)]:
            p = f"{path}.{k}" if path else k
            if k == UNREAD:
                continue
            if k not in a or k not in b:
                if isinstance(a.get(k, b.get(k)), Soft):
                    continue
                if UNREAD in (b if k in a else a):
                    if notes is not None:
                        notes.append("members a driver could not read")
                    continue
                return f"{p} only on one side"
            if d := first_difference(a[k], b[k], p, notes):
                return d
        return None
    if isinstance(a, list) and isinstance(b, list):
        if a == b:
            return None
        if len(a) != len(b):
            return f"{path}: length {len(a)} and {len(b)}"
        for x, y in zip(a, b):
            if d := first_difference(x, y, path + "[]", notes):
                return d
        return None
    if isinstance(a, int) and isinstance(b, str):
        a = as_float(a)
    if isinstance(b, int) and isinstance(a, str):
        b = as_float(b)
    return None if a == b else f"{path}: {str(a)[:60]} and {str(b)[:60]}"


PATTERN = re.compile(r"0x[0-9a-f]+|\d+")


def classes(outcomes: dict[str, dict], key, same=None) -> list[list[str]]:
    groups: list[tuple[object, list[str]]] = []
    for name, o in outcomes.items():
        k = key(o)
        for g in groups:
            if g[0] == k if same is None else same(g[0], k):
                g[1].append(name)
                break
        else:
            groups.append((k, [name]))
    return [g[1] for g in groups]


def compare(outcomes: dict[str, dict], padded=frozenset(), notes=None):
    """The first kind of difference between the variants of one case: (kind, classes, detail).
    `notes` gets the rules of first_difference that were used."""
    outcomes = {k: v for k, v in outcomes.items() if v["s"] != "not run"}
    decoded = {k: v for k, v in outcomes.items() if "n" in v}
    status = classes(outcomes, lambda o: "decoded" if "n" in o else "rejected")
    if len(status) > 1:
        yield "decode result", status, ""
    # the parts below are compared between those that decoded
    for kind, field in (("consumed bytes", "n"), ("field values", "v")):
        if field == "v":
            nast = any(k.startswith("nast-") for k in decoded)
            values = {k: canonical(v["v"], padded, nast) for k, v in decoded.items() if "v" in v}
            g = classes(values, lambda o: o, lambda a, b: first_difference(a, b, "", notes) is None)
            if len(g) > 1:
                detail = first_difference(values[g[0][0]], values[g[1][0]]) or ""
                yield kind, g, detail
        else:
            g = classes(decoded, lambda o: o[field])
            if len(g) > 1:
                yield kind, g, ""
    g = classes(decoded, lambda o: o["s"] == "ok")
    if len(g) > 1:
        yield "encode result", g, ""
    g = classes({k: v for k, v in decoded.items() if v["s"] == "ok"}, lambda o: o["o"])
    if len(g) > 1:
        yield "encoded bytes", g, ""
    crash = [k for k, v in outcomes.items() if v.get("c")]
    if crash:
        yield "crash", [crash, [k for k in outcomes if k not in crash]], ""


def load_known() -> dict:
    return json.loads((HERE / "known.json").read_text())


def padded_fields(known, source: str) -> frozenset:
    return frozenset(f for k in known["padded_fields"] if k["source"] == pl.Path(source).name for f in k["fields"])


def known_reason(known, source: str, kind: str, groups, outcomes) -> str | None:
    for k in known["differences"]:
        if "source" in k and k["source"] != pl.Path(source).name:
            continue
        if "kinds" in k and kind not in k["kinds"]:
            continue
        if "variants" in k and len([g for g in groups if set(g) - set(k["variants"])]) > 1:
            # only these variants may differ from the others
            continue
        if "message" in k:
            # the variants that give this message must be the only ones that differ
            hit = {n for n, o in outcomes.items() if re.search(k["message"], o.get("e", ""))}
            if not hit or len([g for g in groups if set(g) - hit]) > 1:
                continue
        k["used"] = True
        return k["reason"]
    return None


# ---------------------------------------------------------------- main


def crash_type(o: dict) -> str:
    text = PATTERN.sub("N", o["e"])
    return text[:60] if text.startswith(("panic", "exit")) else text.partition(":")[0]


def short(o: dict) -> str:
    if o["s"] == "ok":
        text = f"ok, consumed {o['n']}, encoded {o['o'] or '(empty)'}"
    elif "n" in o:
        text = f"decoded, consumed {o['n']}, {o['s']} error: {o.get('e', '')}"
    else:
        text = f"{o['s']}: {o.get('e', '')}"
    return text[:260]


def test_source(source: str, formats: dict[str, list[bytes]], languages, work: pl.Path, args) -> dict:
    result = {"source": source, "cases": 0, "groups": {}, "problems": [], "stats": collections.Counter()}
    if shutil.disk_usage(work).free < args.min_free_gb * 1e9:
        result["problems"].append(("all", f"not run: less than {args.min_free_gb} GB are free on the disk"))
        return result
    dir = work / hashlib.sha1(source.encode()).hexdigest()[:12]
    dir.mkdir()
    try:
        ebm = dir / "source.ebm"
        try:
            call([TOOLS / f"ebmgen{EXE}", "-i", source, "-o", ebm])
        except (BuildError, sp.TimeoutExpired) as e:
            result["problems"].append(("ebmgen", str(e)))
            return result
        cases = [c for f, seeds in formats.items() for c in make_cases(f, seeds, args)]
        case_file = dir / "cases.txt"
        case_file.write_text("".join(f"{f}\t{d.hex()}\n" for f, d in cases), encoding="utf-8")
        result["cases"] = len(cases)
        outcomes: dict[str, list[dict]] = {}
        for lang in languages:
            sub = dir / lang.name
            sub.mkdir()
            try:
                commands = lang.build(source if lang.reads_source else ebm, sub, list(formats))
                lang_cases = case_file
                if commands and lang.cases_by_code_name:
                    names = lang.code_names(ebm, sub)
                    lang_cases = sub / "cases.txt"
                    lang_cases.write_text("".join(f"{names.get(f, f)}\t{d.hex()}\n" for f, d in cases), encoding="utf-8")
                for variant, command in commands.items():
                    leaks = [] if lang.finds_leaks and not args.no_asan else None
                    stopped: list[str] = []
                    outcomes[variant] = run_variant(command, lang_cases, len(cases), args, leaks=leaks, problems=stopped)
                    result["problems"] += [(variant, text) for text in stopped]
                    if args.reuse:
                        stopped = []
                        outcomes[variant + REUSED] = run_variant(command, lang_cases, len(cases), args, reuse=True, leaks=leaks, problems=stopped)
                        result["problems"] += [(variant + REUSED, text) for text in stopped]
                    result["problems"] += [(variant, text) for text in leaks or []]
                refused = [f for i, (f, _) in enumerate(cases) if not commands or any(outcomes[v][i]["s"] == "refused" for v in commands)]
                for f in dict.fromkeys(refused):
                    result["problems"].append((lang.name, f"error: unsupported format {f}"))
                for v in [n for c in commands for n in (c, c + REUSED) if n in outcomes]:
                    outcomes[v] = [{"s": "not run"} if o["s"] == "refused" else o for o in outcomes[v]]
            except (BuildError, sp.TimeoutExpired) as e:
                result["problems"].append((lang.name, str(e).replace(str(work), "")))
        padded = padded_fields(args.known, source)
        for i, (fmt, data) in enumerate(cases):
            row = {v: o[i] for v, o in outcomes.items()}
            if not row:
                break
            decoded = [o for o in row.values() if "n" in o]
            result["stats"]["decoded by all" if len(decoded) == len(row) else "rejected by all" if not decoded else "mixed"] += 1
            if any(o["s"] == "not run" for o in row.values()):
                result["stats"]["not run by some"] += 1
            notes = []
            # with --reuse, a variant is compared with itself only
            rows = [{v: row[v], v + REUSED: row[v + REUSED]} for v in row if v + REUSED in row] if args.reuse else [row]
            for row in rows:
                differences = list(compare(row, padded, notes))
                for kind, groups, detail in differences:
                    if args.reuse and kind == "crash" and len(groups[0]) == 2:
                        continue  # not because of the object
                    if args.reuse:
                        # everything that belongs to the format is encoded, and that gave the same
                        storage = kind == "field values" and len(differences) == 1
                        reason = "the storage of a branch that is not taken any more (its getter gives nothing)" if storage else None
                    else:
                        reason = known_reason(args.known, source, kind, groups, row)
                    key = (fmt, kind, " | ".join(",".join(g) for g in groups), detail.partition(":")[0],
                           tuple(sorted({crash_type(o) for o in row.values() if o.get("c")})) if kind == "crash" else (), reason)
                    g = result["groups"].setdefault(key, {"count": 0, "input": None})
                    g["count"] += 1
                    if g["input"] is None or len(data) < len(g["input"]):
                        g.update(input=data, detail=detail, row={v: short(o) for v, o in row.items()})
            result["stats"].update(set(notes))
    finally:
        if not args.keep:
            shutil.rmtree(dir, ignore_errors=True)
    return result


def select_sources(args) -> dict[str, dict[str, list[bytes]]]:
    sources: dict[str, dict[str, list[bytes]]] = {}
    if args.source:
        for s in args.source:
            path, _, fmt = s.partition(":")
            if not fmt:
                sys.exit(f"--source needs <file.bgn>:<format>, got {s}")
            sources.setdefault(str(pl.Path(path).resolve()), {}).setdefault(fmt, []).extend(map(bytes.fromhex, args.input))
        return sources
    for x in json.loads((WORK_DIR / "test/inputs.json").read_text()):
        source = str(pl.Path(x["source"].replace("$WORK_DIR", str(WORK_DIR))).resolve())
        if args.filter and not re.search(args.filter, f"{pl.Path(source).name}:{x['format_name']}"):
            continue
        data = read_input(pl.Path(x["binary"].replace("$WORK_DIR", str(WORK_DIR))), x["hex"])
        sources.setdefault(source, {}).setdefault(x["format_name"], []).append(data)
    for x in json.loads((HERE / "cases/cases.json").read_text()):
        source = str((HERE / "cases" / x["source"]).resolve())  # a file of src/test is given as ../../../src/test/...
        if args.filter and not re.search(args.filter, f"{pl.Path(source).name}:{x['format_name']}"):
            continue
        sources.setdefault(source, {}).setdefault(x["format_name"], []).extend(map(bytes.fromhex, x["inputs"]))
    return sources


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("-j", "--jobs", type=int, default=3)
    p.add_argument("-f", "--filter", help="regular expression for <file.bgn>:<format>")
    p.add_argument("-l", "--languages", default=",".join(DEFAULT_LANGUAGES),
                   help=f"comma separated, out of {','.join(LANGUAGES)}; default: %(default)s")
    p.add_argument("--source", action="append", help="<file.bgn>:<format>; used in place of test/inputs.json and cases/")
    p.add_argument("--input", action="append", default=[], help="hex of a seed for --source")
    p.add_argument("--nast-dir", type=lambda x: pl.Path(x).resolve(), default=str(NAST_TOOLS), help="directory of nast2go and nast2ts (or NAST_BIN_DIR); default: %(default)s")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--mutations", type=int, default=16, help="scale of the number of mutations for one seed")
    p.add_argument("--random", type=int, default=60, help="number of random inputs for one format")
    p.add_argument("--max-size", type=int, default=65536)
    p.add_argument("--timeout", type=float, default=5, help="seconds for one case")
    p.add_argument("--max-restarts", type=int, default=20)
    p.add_argument("--max-output", type=int, default=512, help="MB of output of one program for the cases of one source")
    p.add_argument("--min-free-gb", type=float, default=4)
    p.add_argument("--no-asan", action="store_true")
    p.add_argument("--keep", action="store_true", help="keep the work directory")
    p.add_argument("--reuse", action="store_true",
                   help="decode all inputs of a format into one object, and compare with a new object for each input")
    p.add_argument("--json", type=pl.Path, help="write all groups of differences to this file")
    args = p.parse_args()
    args.known = load_known()
    # libebm.so and libfutils.so are next to the generators
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), os.environ.get("LD_LIBRARY_PATH")]))

    began = time.monotonic()
    sources = select_sources(args)
    if not sources:
        sys.exit("no format matches")
    work = pl.Path(tempfile.mkdtemp(prefix="cross_language_"))
    try:
        languages = [LANGUAGES[n]() for n in args.languages.split(",")]
        for lang in languages:
            lang.prepare(work, args)
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(lambda s: test_source(s[0], s[1], languages, work, args), sources.items()))
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)

    new, problems, known, all_groups = 0, 0, collections.Counter(), []
    unsupported = collections.defaultdict(list)
    stats = collections.Counter()
    for r in results:
        stats.update(r["stats"])
        name = pl.Path(r["source"]).name
        for lang, text in r["problems"]:
            if m := re.search(r"error: (?:.*; )?(unsupported .*|.*not supported for this language yet)", text):
                unsupported[name, PATTERN.sub("N", m[1].partition(" (")[0].partition(":")[0])].append(lang)
                continue
            # code that does not compile, and is known not to
            k = next((k for k in args.known["problems"]
                      if k["source"] == name and k["language"] == lang and k["message"] in text), None)
            if k:
                k["used"] = True
                print(f"known problem: {name} [{lang}]: {k['reason']}")
                continue
            problems += 1
            print(f"PROBLEM {name} [{lang}] {text}\n")
        for (fmt, kind, groups, _, _, reason), g in sorted(r["groups"].items(), key=lambda x: (x[0][0], x[0][1], x[0][2])):
            all_groups.append(dict(source=name, format=fmt, kind=kind, classes=groups, known=reason, count=g["count"],
                                   detail=g["detail"], input=g["input"].hex(), outcomes=g["row"]))
            if reason:
                known[reason, name] += g["count"]
                continue
            new += 1
            print(f"DIFFERENCE {name}:{fmt} {kind}: {groups}  ({g['count']} inputs)")
            print(f"  input {g['input'].hex() or '(empty)'}" + (f"  {g['detail']}" if g["detail"] else ""))
            for v, text in g["row"].items():
                print(f"    {v:<10} {text}")
            print()
    for (reason, name), n in sorted(known.items()):
        print(f"known: {name}: {reason} ({n} inputs)")
    unused = 0
    if not args.filter and not args.source and {x.name for x in languages} == set(LANGUAGES):
        for k in args.known["differences"]:
            if not k.get("used"):
                unused += 1
                print(f"UNUSED known.json: {k.get('source', 'all')}: {k['reason']}\n  no input shows this difference now; remove it")
    if not args.filter and not args.source:
        for k in args.known["problems"]:
            if not k.get("used") and k["language"] in {x.name for x in languages}:
                unused += 1
                print(f"UNUSED known.json: {k['source']} [{k['language']}]: {k['reason']}\n  it compiles now, or fails in another way; remove it")
    if args.json:
        args.json.write_text(json.dumps(all_groups, indent=1))
    for (name, text), langs in sorted(unsupported.items()):
        print(f"not supported by {','.join(langs)}: {name}: {text}")
    print(f"{len(sources)} sources, {sum(r['cases'] for r in results)} inputs {dict(stats)}: {new} groups of new differences, "
          f"{problems} problems, {time.monotonic() - began:.0f} s")
    sys.exit(1 if new or problems or unused else 0)


if __name__ == "__main__":
    main()
