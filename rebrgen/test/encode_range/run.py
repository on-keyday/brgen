#!/usr/bin/env python3
"""Checks the range check of encode (ENCODE_INT_RANGE and ENCODE_FLOAT_RANGE).

unictest only decodes and encodes again, where every value fits in its field, so it
does not see what encode does with a value that does not fit. This generates probe.bgn
for each language, sets one field at a time to a value from CASES and encodes. A value
that does not fit in its field must make the encode fail instead of being cut to the
width of the field.

A case is run only where the field of the language can hold the value (STORAGE): a C++
uint8_t cannot be 256, so there is nothing to check. C, Go, Rust and LLVM keep the
fields of U and B behind setters, which test/setter_bounds checks; C has the fields of R.
The formats T* (config.type = u32, ADR 0052) are written as one integer; C keeps their
fields behind setters too.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/encode_range/run.py [-l python,ruby,ts,ts-bigint,java,scala,csharp,cpp,c,lua,php,swift,kotlin,dart,elixir,ada] [--keep] [--ebmgen PATH]

ts-bigint is ebm2ts with --use-bigint, where an integer of more than 32 bits is a bigint.
"""

import argparse
import math
import os
import re
import pathlib as pl
import shutil
import subprocess as sp
import struct
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
LANGUAGES = ["python", "ruby", "ts", "ts-bigint", "java", "scala", "csharp", "cpp", "c", "lua", "php", "swift", "kotlin", "dart", "elixir", "ada"]

# (format, field, index in an array field, value, the encode succeeds)
CASES = [
    ("U", "a", None, 16777215, True),
    ("U", "a", None, 16777216, False),
    ("U", "a", None, -1, False),
    ("U", "b", None, 8388607, True),
    ("U", "b", None, -8388608, True),
    ("U", "b", None, 8388608, False),
    ("U", "b", None, -8388609, False),
    ("R", "c", None, 255, True),
    ("R", "c", None, 256, False),
    ("R", "c", None, -1, False),
    ("R", "d", None, 32767, True),
    ("R", "d", None, -32768, True),
    ("R", "d", None, 32768, False),
    ("R", "d", None, -32769, False),
    ("R", "e", None, 7, True),  # names no member of E, but fits: written as before
    ("R", "e", None, 255, True),
    ("R", "e", None, 256, False),
    ("R", "e", None, -1, False),
    ("R", "f", 1, 65535, True),
    ("R", "f", 1, 65536, False),
    ("R", "f", 1, -1, False),
    ("R", "n", None, 4294967295, True),
    ("R", "n", None, 4294967296, False),
    ("R", "n", None, -1, False),
    ("B", "g", None, 7, True),
    ("B", "g", None, 8, False),
    ("B", "g", None, -1, False),
    ("B", "h", None, 15, True),
    ("B", "h", None, -16, True),
    ("B", "h", None, 16, False),
    ("B", "h", None, -17, False),
    ("P", "inner.p", None, 7, True),
    ("P", "inner.p", None, 8, False),
    ("P", "inner.p", None, -1, False),
    ("P", "inner.k", None, 3, True),
    ("P", "inner.k", None, 4, False),
    ("P", "inner.q", None, 3, True),
    ("P", "inner.q", None, -4, True),
    ("P", "inner.q", None, 4, False),
    ("P", "inner.q", None, -5, False),
] + [
    # config.type = u32 (ADR 0052): the fields are checked before the integer is written
    (fmt, field, None, value, ok)
    for fmt in ("TLL", "TLM", "TBL", "TBM", "TRL", "TRM")
    for field, value, ok in (("k", 16777215, True), ("k", 16777216, False), ("k", -1, False),
                             ("l", 63, True), ("l", -64, True), ("l", 64, False), ("l", -65, False),
                             ("m", 1, True), ("m", 2, False), ("m", -1, False))
] + [
    # 64 bits: a field alone (W), the one field of a config.type of 64 bits (WTU, WTI), and a field
    # of a bit group of more than 64 bits (WB); the least, the largest, -1 and 0, and one out
    (fmt, field, None, value, ok)
    for fmt, field, signed in (("W", "s", True), ("W", "t", False), ("WTI", "w", True), ("WTU", "v", False), ("WB", "y", False))
    for value, ok in (((-(1 << 63), True), ((1 << 63) - 1, True), (-1, True), (0, True), ((1 << 63), False), (-(1 << 63) - 1, False))
                      if signed else
                      ((0, True), ((1 << 64) - 1, True), ((1 << 64), False), (-1, False)))
] + [
    # an f32 or f16 (ADR 0058): what rounds to the largest number is written, what rounds to infinity is not
    # (65519.99609375 is the largest f32 below 65520: some languages hold an f16 in an f32)
    ("FR", field, index, sign * value, ok)
    for field, index, end, largest in (("fx", None, 2.0**128 - 2.0**103, 2.0**128 - 2.0**104), ("fh", None, 65520.0, 65504.0), ("fa", 1, 65520.0, 65504.0))
    for sign in (1, -1)
    for value, ok in ((0.1, True), (largest, True), (math.nextafter(end, 0) if field == "fx" else 65519.99609375, True), (end, False), (1e300, False))
]

# the values the field of each language can hold: (signed, bits); None: any integer
S32, U32, S64, U64 = (True, 32), (False, 32), (True, 64), (False, 64)
# a u64 held in a signed integer of 64 bits as its bits: 2^63 and above are written as negative
U64_BITS = "u64 as bits"
# a float of 32 bits holds only the numbers that are an f32
F32 = "f32"
INNER = ["inner.p", "inner.k", "inner.q"]
STORAGE = {
    "python": {},
    "ruby": {},
    "elixir": {},
    "lua": {"s": S64, "w": S64, "t": U64_BITS, "v": U64_BITS, "y": U64_BITS},  # an integer of 64 bits
    "php": {"s": S64, "w": S64, "t": U64_BITS, "v": U64_BITS, "y": U64_BITS},  # an int of 64 bits
    # a number: only the integers below 2^53 are exact
    "ts": {"s": (True, 54), "w": (True, 54), "t": (False, 53), "v": (False, 53), "y": (False, 53)},
    "ts-bigint": {},
    "java": {**{f: S32 for f in [*"abcdefghklm", *INNER]}, "n": S64, "s": S64, "w": S64, "t": U64_BITS, "v": U64_BITS, "y": U64_BITS},
    "scala": {**{f: S32 for f in [*"abcdefghklm", *INNER]}, "n": S64, "s": S64, "w": S64, "t": U64_BITS, "v": U64_BITS, "y": U64_BITS},
    "csharp": {"a": U32, "b": S32, "c": U32, "d": S32, "e": U32, "f": U32, "n": U32, "g": U32, "h": S32,
               "inner.p": U32, "inner.k": U32, "inner.q": S32,
               "k": U32, "l": S32, "m": U32, "s": S64, "w": S64, "t": U64, "v": U64, "y": U64},
    "cpp": {"a": U32, "b": S32, "c": (False, 8), "d": (True, 16), "e": (False, 8), "f": (False, 16), "n": U32,
            "g": (False, 8), "h": (True, 8), "inner.p": (False, 8), "inner.k": (False, 8), "inner.q": (True, 8),
            "k": U32, "l": (True, 8), "m": (False, 8), "s": S64, "w": S64, "t": U64, "v": U64, "y": U64},
    "c": {"c": (False, 8), "d": (True, 16), "e": S32, "f": (False, 16), "n": U32,
          "s": S64, "w": S64, "t": U64, "v": U64, "y": U64},
    "swift": {"a": U32, "b": S32, "c": (False, 8), "d": (True, 16), "e": (False, 8), "f": (False, 16), "n": U32,
              "g": (False, 8), "h": (True, 8), "inner.p": (False, 8), "inner.k": (False, 8), "inner.q": (True, 8),
              "k": U32, "l": (True, 8), "m": (False, 8), "s": S64, "w": S64, "t": U64, "v": U64, "y": U64},
}
for lang_ in ("java", "scala", "csharp", "cpp", "c"):
    STORAGE[lang_].update({"fx": F32, "fh": F32, "fa": F32})
STORAGE["swift"].update({"fx": F32})
# the same widths: UInt for u24, UByte for an enum of u8 and u2
STORAGE["kotlin"] = STORAGE["swift"]
# an int of 64 bits, as PHP
STORAGE["dart"] = STORAGE["php"]
STORAGE["ada"] = {**STORAGE["swift"], "fh": F32, "fa": F32}


def holds(lang: str, field: str, value: int) -> bool:
    storage = STORAGE[lang]
    if lang == "c" and field not in storage:
        return False
    if field not in storage:
        return True
    if storage[field] == F32:
        return abs(value) < 2.0**128 - 2.0**103
    if storage[field] == U64_BITS:
        signed, bits = U64
    else:
        signed, bits = storage[field]
    low, high = (-(1 << (bits - 1)), (1 << (bits - 1)) - 1) if signed else (0, (1 << bits) - 1)
    return low <= value <= high


def stored(lang: str, field: str, value: int) -> int:
    """The value as the field of the language holds it: a u64 held as its bits is negative from 2^63."""
    if STORAGE[lang].get(field) == U64_BITS and value >= 1 << 63:
        return value - (1 << 64)
    return value


def c_literal(value) -> str:
    """A literal of C and C++ for any value of i64, u64 and f64."""
    if isinstance(value, float):
        return repr(value)
    if value == -(1 << 63):
        return "(-9223372036854775807LL - 1)"
    return f"{value}ULL" if value > (1 << 63) - 1 else f"{value}LL"


def case_name(fmt, field, index, value) -> str:
    return f"{fmt}.{field}{'' if index is None else f'[{index}]'}={value}"


# --no-encode-range-check: the generators leave the checks out. A value that does not fit
# then either loses its upper bits or meets an error of the language, but a field of a bit
# group must still not reach its neighbours: it is written as the value cut to its width
# (REFERENCE case), byte for byte where the runner prints the bytes.
NO_CHECK = False
BIT_FIELDS = {"g": (False, 3), "h": (True, 5), "inner.p": (False, 3), "inner.k": (False, 2), "inner.q": (True, 3)}
REFERENCE = "~cut"
# the message of the check that the generators write ("Probe.g: does not fit in 3 bits", ADR 0074)
GENERATED_CHECK = re.compile(r"does not fit in (\d+ bits?|f\d+)")
# Lua and PHP: the write of the runtime refuses a value out of the width of what it writes
# ("8 does not fit in u3"), also of a field of a bit group, as Python's ValueError for a byte.
# The value is not written, so no neighbour is reached.
LANGUAGE_REFUSES = {"lua", "php"}
LANGUAGE_WRITE_CHECK = re.compile(r"-?\d+ does not fit in [ui]\d+")


def cut(field: str, value: int) -> int:
    signed, bits = BIT_FIELDS[field]
    v = value & ((1 << bits) - 1)
    return v - (1 << bits) if signed and v >> (bits - 1) else v


def cases(lang: str):
    result = [(case_name(fmt, field, index, value), fmt, field, index, value, ok)
              for fmt, field, index, value, ok in CASES if holds(lang, field, value)]
    if NO_CHECK:
        result += [(case_name(fmt, field, index, value) + REFERENCE, fmt, field, index, cut(field, value), True)
                   for fmt, field, index, value, ok in CASES
                   if not ok and field in BIT_FIELDS and holds(lang, field, value) and holds(lang, field, cut(field, value))]
    return result


def lvalue(obj: str, field: str, index) -> str:
    return f"{obj}.{field}" if index is None else f"{obj}.{field}[{index}]"


def run_python(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.py").write_bytes(generate("python", ebm))
    lines = ["import io", "import probe", "def t(name, make, set_):", "    o = make()", "    set_(o)",
             "    try:", "        b = io.BytesIO()", "        o.encode(b)", "        print('CASE', name, 'ok', b.getvalue().hex())",
             "    except Exception as e:", "        print('CASE', name, 'fail', type(e).__name__, e)"]
    for name, fmt, field, index, value, _ in cases("python"):
        owner, _, name_ = field.rpartition(".")
        setter = f"lambda o: setattr(o{'.' + owner if owner else ''}, '{name_}', {value})" if index is None else f"lambda o: o.{field}.__setitem__({index}, {value})"
        lines.append(f"t('{name}', probe.{fmt}, {setter})")
    (dir / "main.py").write_text("\n".join(lines) + "\n")
    return [[sys.executable, dir / "main.py"]]


def run_ruby(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.rb").write_bytes(generate("ruby", ebm))
    lines = ["require_relative 'probe'", "require 'stringio'", "def t(name, o)", "  yield o", "  begin",
             "    o.encode(StringIO.new)", "    puts \"CASE #{name} ok\"", "  rescue => e",
             "    puts \"CASE #{name} fail #{e.class} #{e.message}\"", "  end", "end"]
    for name, fmt, field, index, value, _ in cases("ruby"):
        lines.append(f"t('{name}', {fmt}.new) {{ |o| {lvalue('o', field, index)} = {value} }}")
    (dir / "main.rb").write_text("\n".join(lines) + "\n")
    return [["ruby", dir / "main.rb"]]


# the fields of more than 32 bits, a bigint with --use-bigint
WIDE_FIELDS = {"s", "t", "v", "w", "y"}


def run_ts(dir: pl.Path, ebm: pl.Path, bigint: bool = False) -> list:
    lang = "ts-bigint" if bigint else "ts"
    (dir / "probe.ts").write_bytes(generate("ts", ebm, ["--use-bigint"] if bigint else []))
    lines = ["import * as m from './probe.ts';",
             "const io = () => ({ view: new DataView(new ArrayBuffer(64)), offset: 0 });",
             "function t(name: string, fmt: string, set: (o: any) => void) {",
             "    const o: any = (m as any)[fmt + '_decode'](io());  // all fields 0",
             "    set(o);",
             "    try {", "        (m as any)[fmt + '_encode'](io(), o);", "        console.log(`CASE ${name} ok`);",
             "    } catch (e) {", "        console.log(`CASE ${name} fail ${e}`);", "    }", "}"]
    for name, fmt, field, index, value, _ in cases(lang):
        literal = f"{value}n" if bigint and field in WIDE_FIELDS else str(value)
        lines.append(f"t('{name}', '{fmt}', (o) => {{ {lvalue('o', field, index)} = {literal}; }});")
    (dir / "main.ts").write_text("\n".join(lines) + "\n")
    (dir / "package.json").write_text('{"type": "module"}\n')
    return [["node", dir / "main.ts"]]


def java_literal(lang: str, field: str, value) -> str:
    if isinstance(value, float):
        return f"{value!r}f"
    if STORAGE[lang][field] == U64_BITS or STORAGE[lang][field][1] == 64:
        value = stored(lang, field, value)
        # -2^63 has no literal of its own: 9223372036854775808L is out of the range of a long
        return "(-9223372036854775807L - 1L)" if value == -(1 << 63) else f"{value}L"
    return str(value)


def run_java(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "BgnGenerated.java").write_bytes(generate("java", ebm))
    lines = ["public class Main {",
             "    static void t(String name, Object o, Runnable set, java.util.function.Supplier<byte[]> encode) {",
             "        set.run();",
             "        try {", "            byte[] b = encode.get();", "            StringBuilder h = new StringBuilder();",
             "            for (byte x : b) { h.append(String.format(\"%02x\", x)); }",
             "            System.out.println(\"CASE \" + name + \" ok \" + h);",
             "        } catch (Exception e) {", "            System.out.println(\"CASE \" + name + \" fail \" + e);", "        }",
             "    }", "    public static void main(String[] args) {"]
    for i, (name, fmt, field, index, value, _) in enumerate(cases("java")):
        lines.append(f"        BgnGenerated.{fmt} o{i} = new BgnGenerated.{fmt}();")
        lines.append(f"        t(\"{name}\", o{i}, () -> {{ {lvalue(f'o{i}', field, index)} = {java_literal('java', field, value)}; }}, "
                     f"() -> {{ var out = new java.io.ByteArrayOutputStream(); o{i}.encode(out); return out.toByteArray(); }});")
    lines += ["    }", "}"]
    (dir / "Main.java").write_text("\n".join(lines) + "\n")
    return [["javac", "BgnGenerated.java", "Main.java"], ["java", "-cp", dir, "Main"]]


def run_scala(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.scala").write_bytes(generate("scala", ebm))
    lines = ["object Main {",
             "  def t(name: String, encode: () => Unit): Unit = {",
             "    try {", "      encode()", "      println(\"CASE \" + name + \" ok\")",
             "    } catch {", "      case e: Throwable => println(\"CASE \" + name + \" fail \" + e)", "    }", "  }",
             "  def main(args: Array[String]): Unit = {"]
    for name, fmt, field, index, value, _ in cases("scala"):
        target = f"o.{field}" if index is None else f"o.{field}({index})"
        lines.append(f"    {{ val o = new BgnGenerated.{fmt}(); {target} = {java_literal('scala', field, value)}; "
                     f"t(\"{name}\", () => o.encode(new BgnGenerated.BgnOutput())) }}")
    lines += ["  }", "}"]
    (dir / "Main.scala").write_text("\n".join(lines) + "\n")
    scala_cli = os.environ.get("SCALA_CLI") or shutil.which("scala-cli") or "scala-cli"
    return [[scala_cli, "--power", "run", "--server=false", ".", "--main-class", "Main"]]


CSPROJ = """<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>net8.0</TargetFramework>
    <RollForward>LatestMajor</RollForward>
    <Nullable>disable</Nullable>
    <ImplicitUsings>disable</ImplicitUsings>
    <AssemblyName>probe</AssemblyName>
    <StartupObject>Program</StartupObject>
  </PropertyGroup>
</Project>
"""


def run_csharp(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "BgnGenerated.cs").write_bytes(generate("csharp", ebm))
    lines = ["public class Program {",
             "    static void T(string name, System.Action encode) {",
             "        try {", "            encode();", "            System.Console.WriteLine(\"CASE \" + name + \" ok\");",
             "        } catch (System.Exception e) {",
             "            System.Console.WriteLine(\"CASE \" + name + \" fail \" + e.GetType().Name + \" \" + e.Message);",
             "        }", "    }", "    public static int Main(string[] args) {"]
    for i, (name, fmt, field, index, value, _) in enumerate(cases("csharp")):
        type_ = {S32: "int", U32: "uint", S64: "long", U64: "ulong", F32: "float"}[STORAGE["csharp"][field]]
        literal = f"{value}UL" if value > (1 << 63) - 1 else ("(-9223372036854775807L - 1L)" if value == -(1 << 63) else f"{value}L")
        literal = repr(value) if isinstance(value, float) else literal
        lines.append(f"        {{ var o = new BgnGenerated.{fmt}(); {lvalue('o', field, index)} = unchecked(({type_})({literal})); "
                     f"T(\"{name}\", () => o.encode(new System.IO.MemoryStream())); }}")
    lines += ["        return 0;", "    }", "}"]
    (dir / "Program.cs").write_text("\n".join(lines) + "\n")
    (dir / "probe.csproj").write_text(CSPROJ)
    return [["dotnet", "build", "-nologo", "-v", "quiet", "-o", dir / "out"], ["dotnet", dir / "out" / "probe.dll"]]


def futils_include() -> str:
    futils = os.environ.get("FUTILS_DIR", "/opt/futils")
    for candidate in (pl.Path(futils) / "src" / "include", pl.Path(futils) / "include"):
        if candidate.is_dir():
            return str(candidate)
    return futils


def run_cpp(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.hpp").write_bytes(generate("cpp", ebm))
    lines = ["#include <cstdio>", "#include <cstdint>", "#include <array>", '#include "probe.hpp"',
             "template <class T, class F> void t(const char* name, F set) {",
             "    T o{};", "    set(o);", "    std::array<std::uint8_t, 64> buf{};",
             "    ::futils::binary::writer w{::futils::view::wvec(buf.data(), buf.size())};",
             "    auto err = o.encode(w);",
             '    std::printf("CASE %s %s\\n", name, err ? "fail" : "ok");', "}", "int main() {"]
    for name, fmt, field, index, value, _ in cases("cpp"):
        target = lvalue("o", field, index)
        lines.append(f'    t<{fmt}>("{name}", [](auto& o) {{ {target} = static_cast<std::remove_cvref_t<decltype({target})>>({c_literal(value)}); }});')
    lines += ["    return 0;", "}"]
    (dir / "main.cpp").write_text("\n".join(lines) + "\n")
    return [["clang++", "-std=c++20", "-w", "-I", futils_include(), dir / "main.cpp", "-o", dir / "main"], [dir / "main"]]


def run_c(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.h").write_bytes(generate("c", ebm))
    lines = ["#include <stdio.h>", "#include <stdlib.h>", "#include <string.h>", "#include <stdbool.h>",
             "#define EBM_FUNCTION_PROLOGUE() do {} while (0)", "#define EBM_FUNCTION_EPILOGUE() do {} while (0)",
             '#include "probe.h"',
             "static void on_error(const char* msg) { (void)msg; }",
             "int main(void) {", "    uint8_t buf[64];"]
    for name, fmt, field, index, value, _ in cases("c"):
        target = lvalue("o", field, index)
        cast = "(E)" if field == "e" else ""
        lines.append(f"    {{ {fmt} o; memset(&o, 0, sizeof o); {target} = {cast}({c_literal(value)}); "
                     f"EncoderInput in = {{.data = buf, .data_end = buf + sizeof buf, .offset = 0, .set_last_error = on_error}}; "
                     f'printf("CASE %s %s\\n", "{name}", {fmt}_encode(&o, &in) == 0 ? "ok" : "fail"); }}')
    lines += ["    return 0;", "}"]
    (dir / "main.c").write_text("\n".join(lines) + "\n")
    return [["clang", "-std=gnu17", "-w", dir / "main.c", "-o", dir / "main"], [dir / "main"]]


def run_lua(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.lua").write_bytes(generate("lua", ebm))
    lines = ["local m = dofile('probe.lua')", "local function t(name, o)",
             "    local ok, e = pcall(o.encode, o)",
             "    print('CASE ' .. name .. (ok and ' ok' or (' fail ' .. tostring(e))))", "end"]
    for name, fmt, field, index, value, _ in cases("lua"):
        # an array other than a byte array is a table, 1 for the first element
        target = f"o.{field}" if index is None else f"o.{field}[{index + 1}]"
        value = stored("lua", field, value)
        # -2^63 has no literal of its own: 9223372036854775808 is a float
        literal = "math.mininteger" if value == -(1 << 63) else str(value)
        lines.append(f"do local o = m.{fmt}.new(); {target} = {literal}; t('{name}', o) end")
    (dir / "main.lua").write_text("\n".join(lines) + "\n")
    lua = shutil.which("lua5.4") or shutil.which("lua") or os.environ.get("LUA") or "lua"
    return [[lua, "main.lua"]]


def run_php(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.php").write_bytes(generate("php", ebm))
    lines = ["<?php", "declare(strict_types=1);",
             "set_error_handler(function ($n, $m) { throw new \\ErrorException($m); });",
             "require __DIR__ . '/probe.php';",
             "function t(string $name, object $o): void {",
             "    try {", "        $o->encode();", "        echo \"CASE $name ok\\n\";",
             "    } catch (\\Throwable $e) {", "        echo \"CASE $name fail \", get_class($e), ' ', $e->getMessage(), \"\\n\";", "    }", "}"]
    for name, fmt, field, index, value, _ in cases("php"):
        # a member of a member (P.inner.p) is $o->inner->p
        member = field.replace(".", "->")
        target = f"$o->{member}" if index is None else f"$o->{member}[{index}]"
        value = stored("php", field, value)
        # -2^63 has no literal of its own: 9223372036854775808 is a float
        literal = "\\PHP_INT_MIN" if value == -(1 << 63) else str(value)
        lines.append(f"$o = new \\Brgen\\{fmt}(); {target} = {literal}; t('{name}', $o);")
    (dir / "main.php").write_text("\n".join(lines) + "\n")
    return [[shutil.which("php") or os.environ.get("PHP") or "php", "main.php"]]


def run_swift(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.swift").write_bytes(generate("swift", ebm))
    lines = ["func t(_ name: String, _ body: () throws -> [UInt8]) {",
             "    do {", "        _ = try body()", '        print("CASE \\(name) ok")',
             "    } catch {", '        print("CASE \\(name) fail \\(error)")', "    }", "}"]
    for name, fmt, field, index, value, _ in cases("swift"):
        enum = {"e": "E", "inner.k": "K"}.get(field)
        v = f"{enum}(rawValue: {value})" if enum else str(value)
        lines.append(f't("{name}") {{ let o = {fmt}(); {lvalue("o", field, index)} = {v}; return try o.encode() }}')
    (dir / "main.swift").write_text("\n".join(lines) + "\n")
    return [["swiftc", "-module-cache-path", dir / "module_cache", "-o", dir / "main", dir / "main.swift", dir / "probe.swift"], [dir / "main"]]


def run_kotlin(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.kt").write_bytes(generate("kotlin", ebm))
    unsigned = {f for f, storage in STORAGE["kotlin"].items() if storage != F32 and not storage[0]}
    lines = ["fun t(name: String, body: () -> ByteArray) {",
             "    try {", "        body()", '        println("CASE $name ok")',
             "    } catch (e: Exception) {", '        println("CASE $name fail $e")', "    }", "}",
             "fun main() {"]
    for name, fmt, field, index, value, _ in cases("kotlin"):
        enum = {"e": "E", "inner.k": "K"}.get(field)
        # an unsigned field takes an unsigned literal; an enum, its raw value
        v = f"{enum}(({value}).toUByte())" if enum else f"{value}u" if field in unsigned else str(value)
        if STORAGE["kotlin"].get(field) == F32:
            v += "f"
        if value == -(1 << 63):
            v = "Long.MIN_VALUE"  # 9223372036854775808 is not a literal of Kotlin
        lines.append(f'    t("{name}") {{ val o = {fmt}(); {lvalue("o", field, index)} = {v}; o.encode() }}')
    lines.append("}")
    (dir / "main.kt").write_text("\n".join(lines) + "\n")
    kotlinc = shutil.which("kotlinc") or os.environ.get("KOTLINC") or "kotlinc"
    return [[kotlinc, "-nowarn", "-include-runtime", "-d", dir / "main.jar", dir / "main.kt", dir / "probe.kt"], ["java", "-jar", dir / "main.jar"]]


def run_dart(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.dart").write_bytes(generate("dart", ebm))
    lines = ["import 'probe.dart';",
             "void t(String name, Object Function() body) {",
             "  try {", "    body();", "    print('CASE $name ok');",
             "  } catch (e) {", "    print('CASE $name fail $e');", "  }", "}",
             "void main() {"]
    for name, fmt, field, index, value, _ in cases("dart"):
        enum = {"e": "E", "inner.k": "K"}.get(field)
        value = stored("dart", field, value)
        # -2^63 is the minus of a literal that is not an int
        literal = "(-0x7fffffffffffffff - 1)" if value == -(1 << 63) else str(value)
        v = f"{enum}({literal})" if enum else literal
        lines.append(f"  t('{name}', () {{ final o = {fmt}(); {lvalue('o', field, index)} = {v}; return o.encode(); }});")
    lines.append("}")
    (dir / "main.dart").write_text("\n".join(lines) + "\n")
    dart = shutil.which("dart") or os.environ.get("DART") or "dart"
    return [[dart, "--suppress-analytics", "compile", "exe", "-o", dir / "main.exe", dir / "main.dart"], [dir / "main.exe"]]


def run_elixir(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.ex").write_bytes(generate("elixir", ebm, ["--module-name", "Probe"]))
    lines = ["t = fn name, module, change ->",
             "  case module.encode(change.(module.new())) do",
             "    {:ok, _} -> IO.puts(\"CASE #{name} ok\")",
             "    {:error, kind, message} -> IO.puts(\"CASE #{name} fail #{kind}: #{message}\")",
             "  end", "end"]
    for name, fmt, field, index, value, _ in cases("elixir"):
        if isinstance(value, float) and "." not in repr(value):
            value = repr(value).replace("e", ".0e")
        change = f"put_in(o.{field}, {value})" if index is None else f"update_in(o.{field}, &List.replace_at(&1, {index}, {value}))"
        lines.append(f't.("{name}", Probe.{fmt}, fn o -> {change} end)')
    (dir / "main.exs").write_text("\n".join(lines) + "\n")
    return [["elixirc", "-o", dir, dir / "probe.ex"], ["elixir", "-pa", dir, dir / "main.exs"]]


def run_ada(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.ada").write_bytes(generate("ada", ebm, ["--package-name=Probe"]))
    lines = ["with Ada.Text_IO;", "with Bgn;", "with Probe;", "use type Bgn.F32, Bgn.I8, Bgn.I16, Bgn.I32, Bgn.I64;", "procedure Main is", "   Output : Bgn.Byte_Vector;", "   St : Bgn.Status;",
             "   procedure T (Name : String) is", "   begin",
             '      Ada.Text_IO.Put_Line ("CASE " & Name & (if St.Ok then " ok" else " fail " & Bgn.Image (St)));', "   end T;", "begin"]
    for name, fmt, field, index, value, _ in cases("ada"):
        place = f"O.{field}" + ("" if index is None else f" ({index})")
        if isinstance(value, float):
            # a literal that rounds down to the largest f32 is out of range for Ada
            value = struct.unpack("<f", struct.pack("<f", value))[0]
            literal = f"{int(value)}.0" if value.is_integer() else f"{value:.60f}"
        else:
            literal = f"{value}"
        lines.append(f'   declare O : Probe.{fmt}; begin {place} := {literal}; Probe.Encode (O, Output, St); T ("{name}"); end;')
    lines.append("end Main;")
    (dir / "main.adb").write_text("\n".join(lines) + "\n")
    sp.run(["gnatchop", "-gnat2022", "-q", "-w", "probe.ada"], check=True, cwd=dir)
    return [["gnatmake", "-q", "-gnat2022", "-gnatws", "-D", dir, "-o", dir / "main", dir / "main.adb"], [dir / "main"]]


RUNNERS = {"python": run_python, "ruby": run_ruby, "ts": run_ts, "ts-bigint": lambda dir, ebm: run_ts(dir, ebm, bigint=True), "java": run_java, "scala": run_scala,
           "csharp": run_csharp, "cpp": run_cpp, "c": run_c, "lua": run_lua, "php": run_php,
           "swift": run_swift, "kotlin": run_kotlin, "dart": run_dart, "elixir": run_elixir, "ada": run_ada}


GENERATOR_FLAGS = []


def generate(lang: str, ebm: pl.Path, flags: list = []) -> bytes:
    return sp.run([WORK_DIR / "tool" / f"ebm2{lang}", "-i", ebm, *GENERATOR_FLAGS, *flags], check=True, capture_output=True).stdout


def check(lang: str, output: str) -> int:
    got = {}
    for line in output.splitlines():
        if line.startswith("CASE "):
            parts = line.split(" ", 3)
            got[parts[1]] = (parts[2] == "ok", parts[3] if len(parts) > 3 else "")
    fails = 0
    for name, _, field, _, _, ok in cases(lang):
        note = ""
        if name not in got:
            result = "MISSING"
        elif not NO_CHECK or ok:
            result = "PASS" if got[name][0] == ok else "FAIL"
        elif GENERATED_CHECK.search(got[name][1]):
            result = "FAIL"  # the check is still there
        elif lang in LANGUAGE_REFUSES and not got[name][0] and LANGUAGE_WRITE_CHECK.search(got[name][1]):
            result = "PASS"  # refused by the write of the language
            note = got[name][1][:60]
        elif field in BIT_FIELDS:
            # written, cut to the width of the field (the same bytes as the cut value)
            reference = got.get(name + REFERENCE)
            same = reference is None or not reference[1] or reference[1] == got[name][1]
            result = "PASS" if got[name][0] and same else "FAIL"
            note = got[name][1]
        else:
            result = "PASS"  # whatever the language does with it, reported below
            note = got[name][1][:60]
        fails += result != "PASS"
        shown = '-' if name not in got else ('ok' if got[name][0] else 'fail')
        want = 'ok' if ok else ('fail' if not NO_CHECK else 'any')
        print(f"{lang:7} {name:27} want={want:4} got={shown:4} {result} {note}")
    return fails


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(LANGUAGES))
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--ebmgen", default=str(WORK_DIR / "tool" / "ebmgen"), help="the ebmgen to test (default: tool/ebmgen)")
    parser.add_argument("--no-encode-range-check", action="store_true",
                        help="generate without the checks and see that a field of a bit group is cut to its width")
    args = parser.parse_args()
    global NO_CHECK
    if args.no_encode_range_check:
        NO_CHECK = True
        GENERATOR_FLAGS.append("--no-encode-range-check")
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="encode_range_"))
    failed = []
    try:
        ebm = work / "probe.ebm"
        sp.run([args.ebmgen, "-i", HERE / "probe.bgn", "-o", ebm], check=True, capture_output=True)
        for lang in args.languages.split(","):
            dir = work / lang
            dir.mkdir()
            output = None
            for command in RUNNERS[lang](dir, ebm):
                r = sp.run(command, cwd=dir, capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"== {lang}: {' '.join(map(str, command))} failed\n{r.stdout}{r.stderr}")
                    output = None
                    break
                output = r.stdout
            if output is None or check(lang, output) != 0:
                failed.append(lang)
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print("failed: " + ", ".join(failed) if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
