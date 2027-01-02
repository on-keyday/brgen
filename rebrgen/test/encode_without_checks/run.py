#!/usr/bin/env python3
"""Checks encode_without_checks (ebmgen --encode-without-checks, ADR 0087) in each language.

A case decodes good bytes, puts one wrong value in the object, and writes it twice. `encode` must
refuse the object, `encode_without_checks` must write the bytes of the case, and the decode of those
bytes must fail, with the field of the case in its message where the language has the field there.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/encode_without_checks/run.py [-l go,python,...] [-j N] [--keep] [--ebmgen PATH]
"""

import argparse
import concurrent.futures
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
EBMCG = WORK_DIR / "src" / "ebmcg"
TOOLS = WORK_DIR / "tool"
FLAGS = []  # for all the generators

FAIL = "fail"
GOOD = object()  # the decode takes the bytes
SHORTER = object()  # one element less, where the language can hold a fixed array of another length

# (name, format, good bytes, the field and its wrong value, what encode gives, what encode_without_checks
#  gives, the field that the decode of it names); a field with a number in it is an element
CASES = [
    ("assert", "Assert", "05", "x", 20, FAIL, "14", "Assert.x"),
    ("fixed", "Fixed", "0301", "x", 5, FAIL, "0501", "Fixed.x"),
    ("magic", "Magic", "504e4701", "magic", b"PNX", FAIL, "504e5801", "Magic.magic"),
    # all zeros are "not set": encode writes the string of the .bgn (ADR 0093)
    ("magic_unset", "Magic", "504e4701", "magic", b"\0\0\0", "504e4701", "00000001", "Magic.magic"),
    ("bytes", "RawBytes", "020102", "n", 5, FAIL, "050102", "RawBytes.data"),
    ("words", "Words", "0200010002", "n", 3, FAIL, "0300010002", "Words.data"),
    ("bits", "Bits", "45", "version", 5, FAIL, "55", "Bits.version"),
    ("fixed_array", "FixedArray", "0102030405", "data", SHORTER, FAIL, "01020305", "FixedArray"),
    ("nested", "Outer", "0107", "inner.v", 8, FAIL, "0108", "Inner.v"),
    ("element", "Table", "020707", "items.1.v", 8, FAIL, "020708", "Inner.v"),
    ("subrange", "Sub", "010709", "n", 2, FAIL, "020709", "Sub.inner"),
    # encode makes n and data again from body: what is in them is not seen
    ("made_again", "Top", "0109", "n", 3, "0109", "0309", "Top.data"),
    # the function of the length of data fails for it
    ("fn_length", "Halves", "040102", "n", 5, FAIL, "050102", "x % 2 == 0"),
    ("arm_check", "Arm", "0105", "x", 20, FAIL, "0114", "Arm"),
    ("arm_error", "Arm", "020506", "kind", 3, FAIL, "0305", "unknown kind"),
    ("own_encode", "Own", "05", "x", 20, FAIL, "14", "Own"),
    # a checksum is not checked by the codec: encode gives the same (ADR 0026)
    ("checksum", "Sum", "0505", "sum", 9, "0509", "0509", GOOD),
    # what cannot be written is refused by both: the arm of 2 is not there
    ("no_arm", "Arm", "0105", "kind", 2, FAIL, FAIL, None),
    # encode reads a field of the case that kind chooses, and the union holds the other (ADR 0092)
    ("other_case", "Reads", "010005", "inner.kind", 0, FAIL, FAIL, None),
    # the string that ends the array is in it (ADR 0093): decode of those bytes takes another value
    ("mark_in_data", "Line", "410a420d0a07", "text.0", 13, FAIL, "0d0a420d0a07", None),
    ("mark_overlap", "Twice", "786261626162", "text.0", 97, FAIL, "616261626162", None),
    ("mark_not_there", "Line", "41420d0a07", "text.1", 13, "410d0d0a07", "410d0d0a07", None),
    ("mark_element", "Anys", "07080907", "items.1.v", 9, FAIL, "07090907", None),
    ("mark_words", "Pairs", "414243440d0a", "text.1", 0x0D0A, FAIL, "41420d0a0d0a", None),
    ("mark_mapped", "Masked", "0143420007", "key", 0x43, FAIL, "4301000007", None),
    # no 4 bits are 20; only where the language holds it
    ("too_wide", "Bits", "45", "low", 20, FAIL, FAIL, None),
]

# the languages whose integers hold a 20 in a field of 4 bits, where no setter is before the field
HOLDS_WIDE = {"python", "ruby", "ts", "java", "scala", "csharp", "lua", "php", "swift", "kotlin", "dart", "elixir", "ada",
              "cpp", "nim", "d", "ocaml", "odin", "julia", "hike"}
# the languages where a [4]u8 can have 3 elements
HOLDS_SHORTER = {"python", "ruby", "ts", "java", "scala", "csharp", "lua", "php", "swift", "kotlin", "dart", "elixir", "ocaml", "julia"}
# the languages where `o.text[1] = v` sets an element of a [..]u16
SETS_WORD = {"python", "ruby", "ts", "csharp", "go", "rust", "rattle", "cpp", "swift", "dart", "nim", "d", "odin", "zig"}
# the languages whose errors have no text: the decode only has to fail
NO_TEXT = {"c", "cpp", "zig", "llvm", "hike"}
# the languages whose error of an input that ends too early does not name the field
NO_FIELD_AT_END = {"lua": "unexpected EOF", "php": "unexpected EOF"}
# encode does not see it either: TypeScript sees that there is no arm, but not that the object of another arm is
# there. It writes a 0 for the field
KNOWN = {}


def cases(lang: str) -> list:
    return [c for c in CASES if (c[0] != "too_wide" or lang in HOLDS_WIDE) and (c[4] is not SHORTER or lang in HOLDS_SHORTER) and (c[1] != "Pairs" or lang in SETS_WORD)]


def parts(field: str) -> list:
    return [int(p) if p.isdigit() else p for p in field.split(".")]


def place(field: str, index="[{}]", member=".{}", first=0, obj="o") -> str:
    for p in parts(field):
        obj += index.format(p + first) if isinstance(p, int) else member.format(p)
    return obj


def numbers(data, each="{}", sep=", ") -> str:
    return sep.join(each.format(b) for b in (bytes.fromhex(data) if isinstance(data, str) else data))


def generate(lang: str, ebm: pl.Path, out: pl.Path, *flags):
    out.write_bytes(sp.run([TOOLS / f"ebm2{lang}", "-i", ebm, *flags, *FLAGS], check=True, capture_output=True).stdout)


def text_with(c) -> bytes:
    """the bytes of `text` of a case (text is first in its format) after the change of one of them"""
    text = bytearray.fromhex(c[2])[:-3 if c[1] == "Line" else -4]  # without the string and what is after it
    text[int(c[3].removeprefix("text."))] = c[4]
    return bytes(text)


def is_byte_of_text(c) -> bool:
    return c[3].startswith("text.") and c[1] != "Pairs"


def assign(lang: str, field: str, value, lhs: str, bytes_literal: str, shorter: str = "") -> str:
    """lhs = value, where bytes_literal has a {} for the numbers and shorter is the whole statement"""
    if value is SHORTER:
        return shorter
    return f"{lhs} = {bytes_literal.format(numbers(value)) if isinstance(value, bytes) else value}"


# Each run_<language> writes a program that prints, for a case and for each of encode, unchecked (the
# encode_without_checks) and decode (of the bytes that unchecked must give),
#     CASE <name> <what> ok <hex>        or        CASE <name> <what> fail <message>
# and gives the commands that build and run it.


def decoded_bytes(case) -> str:
    return case[2] if case[6] == FAIL else case[6]


def run_python(dir, ebm):
    generate("python", ebm, dir / "probe.py")
    lines = ["import io", "import probe", "def t(name, what, f):", "    try:", "        print('CASE', name, what, 'ok', f().hex())",
             "    except Exception as e:", "        print('CASE', name, what, 'fail', e)",
             "def read(f, data):", "    o = f()", "    o.decode(io.BytesIO(data))", "    return o",
             "def write(encode):", "    b = io.BytesIO()", "    encode(b)", "    return b.getvalue()"]
    for c in cases("python"):
        name, fmt, good, field, value = c[:5]
        lines += [f"o = read(probe.{fmt}, bytes.fromhex('{good}'))",
                  assign("python", field, value, place(field), "bytes([{}])", "o.data = o.data[:-1]"),
                  f"t('{name}', 'unchecked', lambda: write(o.encode_without_checks))", f"t('{name}', 'encode', lambda: write(o.encode))",
                  f"t('{name}', 'decode', lambda: read(probe.{fmt}, bytes.fromhex('{decoded_bytes(c)}')) and b'')"]
    (dir / "main.py").write_text("\n".join(lines) + "\n")
    return [[sys.executable, dir / "main.py"]]


def run_ruby(dir, ebm):
    generate("ruby", ebm, dir / "probe.rb")
    lines = ["require_relative 'probe'", "require 'stringio'", "def t(name, what)", "  puts \"CASE #{name} #{what} ok #{yield.unpack1('H*')}\"",
             "rescue => e", "  puts \"CASE #{name} #{what} fail #{e.message}\"", "end",
             "def read(f, hex)", "  o = f.new", "  o.decode(StringIO.new([hex].pack('H*')))", "  o", "end",
             "def write(o, m)", "  b = StringIO.new(String.new)", "  o.send(m, b)", "  b.string", "end"]
    for c in cases("ruby"):
        name, fmt, good, field, value = c[:5]
        lines += [f"o = read({fmt}, '{good}')", assign("ruby", field, value, place(field), "[{}]", "o.data = o.data[0...-1]"),
                  f"t('{name}', 'unchecked') {{ write(o, :encode_without_checks) }}", f"t('{name}', 'encode') {{ write(o, :encode) }}",
                  f"t('{name}', 'decode') {{ read({fmt}, '{decoded_bytes(c)}'); '' }}"]
    (dir / "main.rb").write_text("\n".join(lines) + "\n")
    return [["ruby", dir / "main.rb"]]


def run_ts(dir, ebm):
    generate("ts", ebm, dir / "probe.ts")
    lines = ["import * as m from './probe.ts';",
             "const io = (data: number[], size: number) => { const a = new Uint8Array(size); a.set(data); return { view: new DataView(a.buffer), offset: 0 }; };",
             "const hex = (a: Uint8Array) => Array.from(a, (x) => x.toString(16).padStart(2, '0')).join('');",
             "function t(name: string, what: string, f: () => string) {",
             "    try { console.log(`CASE ${name} ${what} ok ${f()}`); } catch (e) { console.log(`CASE ${name} ${what} fail ${e}`); }", "}",
             "const read = (fmt: string, data: number[]) => (m as any)[fmt + '_decode'](io(data, data.length));",
             "const write = (fmt: string, o: any) => { const w = io([], 64); (m as any)[fmt](w, o); return hex(new Uint8Array(w.view.buffer, 0, w.offset)); };"]
    for c in cases("ts"):
        name, fmt, good, field, value = c[:5]
        lines += ["{", f"    const o: any = read('{fmt}', [{numbers(good)}]);",
                  "    " + assign("ts", field, value, place(field), "Uint8Array.from([{}])", "o.data = o.data.slice(0, -1)") + ";",
                  f"    t('{name}', 'unchecked', () => write('{fmt}_encodeWithoutChecks', o));", f"    t('{name}', 'encode', () => write('{fmt}_encode', o));",
                  f"    t('{name}', 'decode', () => {{ read('{fmt}', [{numbers(decoded_bytes(c))}]); return ''; }});", "}"]
    (dir / "main.ts").write_text("\n".join(lines) + "\n")
    (dir / "package.json").write_text('{"type": "module"}\n')
    return [["node", "--no-warnings", dir / "main.ts"]]


def run_java(dir, ebm):
    generate("java", ebm, dir / "BgnGenerated.java")
    lines = ["public class Main {", "    interface Codec { byte[] run(); }",
             "    static byte[] b(int... a) { byte[] r = new byte[a.length]; for (int i = 0; i < a.length; i++) { r[i] = (byte) a[i]; } return r; }",
             "    static void w(String name, String what, Codec f) {",
             "        try {", "            byte[] out = f.run();", "            StringBuilder h = new StringBuilder();",
             "            for (byte x : out) { h.append(String.format(\"%02x\", x)); }",
             "            System.out.println(\"CASE \" + name + \" \" + what + \" ok \" + h);",
             "        } catch (Exception e) {", "            System.out.println(\"CASE \" + name + \" \" + what + \" fail \" + e);", "        }", "    }",
             "    public static void main(String[] args) {"]
    for i, c in enumerate(cases("java")):
        name, fmt, good, field, value = c[:5]
        lines += [f"        BgnGenerated.{fmt} o{i} = new BgnGenerated.{fmt}();", f"        o{i}.decode(b({numbers(good)}));",
                  "        " + assign("java", field, value, place(field, obj=f"o{i}"), "b({})", f"o{i}.data = java.util.Arrays.copyOf(o{i}.data, 3)") + ";",
                  f"        w(\"{name}\", \"unchecked\", o{i}::encodeWithoutChecks);", f"        w(\"{name}\", \"encode\", o{i}::encode);",
                  f"        w(\"{name}\", \"decode\", () -> {{ new BgnGenerated.{fmt}().decode(b({numbers(decoded_bytes(c))})); return new byte[0]; }});"]
    lines += ["    }", "}"]
    (dir / "Main.java").write_text("\n".join(lines) + "\n")
    return [["javac", "-encoding", "UTF-8", "BgnGenerated.java", "Main.java"], ["java", "-cp", dir, "Main"]]


def run_scala(dir, ebm):
    generate("scala", ebm, dir / "probe.scala")
    lines = ["object Main {", "  import BgnGenerated._", "  def b(a: Int*): Array[Byte] = a.map(_.toByte).toArray",
             "  def w(name: String, what: String, f: () => Array[Byte]): Unit = {",
             "    try {", "      val out = f()", "      println(s\"CASE $name $what ok \" + out.map(x => \"%02x\".format(x)).mkString)",
             "    } catch {", "      case e: Exception => println(s\"CASE $name $what fail $e\")", "    }", "  }",
             "  def main(args: Array[String]): Unit = {"]
    for c in cases("scala"):
        name, fmt, good, field, value = c[:5]
        lines += ["    {", f"      val o = new {fmt}()", f"      o.decode(b({numbers(good)}))",
                  "      " + assign("scala", field, value, place(field, index="({})"), "b({})", "o.data = o.data.take(3)"),
                  f"      w(\"{name}\", \"unchecked\", () => o.encodeWithoutChecks())", f"      w(\"{name}\", \"encode\", () => o.encode())",
                  f"      w(\"{name}\", \"decode\", () => {{ new {fmt}().decode(b({numbers(decoded_bytes(c))})); Array[Byte]() }})", "    }"]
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


def run_csharp(dir, ebm):
    generate("csharp", ebm, dir / "BgnGenerated.cs")
    lines = ["public class Program {", "    static byte[] B(params byte[] a) { return a; }",
             "    static void W(string name, string what, System.Func<byte[]> f) {",
             "        try {", "            byte[] o = f();",
             "            System.Console.WriteLine(\"CASE \" + name + \" \" + what + \" ok \" + System.Convert.ToHexString(o).ToLowerInvariant());",
             "        } catch (System.Exception e) {", "            System.Console.WriteLine(\"CASE \" + name + \" \" + what + \" fail \" + e.Message);", "        }", "    }",
             "    public static int Main(string[] args) {"]
    for c in cases("csharp"):
        name, fmt, good, field, value = c[:5]
        lines += ["        {", f"            var o = new BgnGenerated.{fmt}();", f"            o.decode(B({numbers(good)}));",
                  "            " + assign("csharp", field, value, place(field), "B({})", "o.data = o.data[..3]") + ";",
                  f"            W(\"{name}\", \"unchecked\", () => o.encodeWithoutChecks());", f"            W(\"{name}\", \"encode\", () => o.encode());",
                  f"            W(\"{name}\", \"decode\", () => {{ new BgnGenerated.{fmt}().decode(B({numbers(decoded_bytes(c))})); return new byte[0]; }});", "        }"]
    lines += ["        return 0;", "    }", "}"]
    (dir / "Program.cs").write_text("\n".join(lines) + "\n")
    (dir / "probe.csproj").write_text(CSPROJ)
    # no build server: it would outlive the run and hold the work directory
    return [["dotnet", "build", "-nologo", "-v", "quiet", "-o", dir / "out", "-p:UseSharedCompilation=false", "--disable-build-servers"],
            ["dotnet", dir / "out" / "probe.dll"]]


def run_kotlin(dir, ebm):
    generate("kotlin", ebm, dir / "probe.kt")
    lines = ["fun b(vararg a: Int): ByteArray = ByteArray(a.size) { a[it].toByte() }",
             "fun t(name: String, what: String, f: () -> ByteArray) {",
             "    try {", "        println(\"CASE $name $what ok \" + f().joinToString(\"\") { \"%02x\".format(it) })",
             "    } catch (e: Exception) {", "        println(\"CASE $name $what fail $e\")", "    }", "}", "fun main() {"]
    for c in cases("kotlin"):
        name, fmt, good, field, value = c[:5]
        lines += ["    run {", f"        val o = {fmt}.decode(b({numbers(good)})).first",
                  "        " + assign("kotlin", field, f"{value}.toByte()" if is_byte_of_text(c) else f"{value}u" if isinstance(value, int) else value, place(field), "b({})", "o.data = o.data.copyOf(3)"),
                  f"        t(\"{name}\", \"unchecked\") {{ o.encodeWithoutChecks() }}", f"        t(\"{name}\", \"encode\") {{ o.encode() }}",
                  f"        t(\"{name}\", \"decode\") {{ {fmt}.decode(b({numbers(decoded_bytes(c))})); b() }}", "    }"]
    lines.append("}")
    (dir / "main.kt").write_text("\n".join(lines) + "\n")
    kotlinc = shutil.which("kotlinc") or os.environ.get("KOTLINC") or "kotlinc"
    return [[kotlinc, "-nowarn", "-include-runtime", "-d", dir / "main.jar", dir / "main.kt", dir / "probe.kt"], ["java", "-jar", dir / "main.jar"]]


def run_swift(dir, ebm):
    generate("swift", ebm, dir / "probe.swift")
    lines = ["func t(_ name: String, _ what: String, _ f: () throws -> [UInt8]) {", "    do {",
             "        let hex = try f().map { (b: UInt8) -> String in let s = String(b, radix: 16); return s.count == 1 ? \"0\" + s : s }.joined()",
             "        print(\"CASE \\(name) \\(what) ok \\(hex)\")", "    } catch {", "        print(\"CASE \\(name) \\(what) fail \\(error)\")", "    }", "}"]
    for c in cases("swift"):
        name, fmt, good, field, value = c[:5]
        lines += ["do {", f"    let o = try {fmt}.decode([{numbers(good)}]).value",
                  "    " + assign("swift", field, value, place(field), "[{}]", "o.data.removeLast()"),
                  f"    t(\"{name}\", \"unchecked\") {{ try o.encodeWithoutChecks() }}", f"    t(\"{name}\", \"encode\") {{ try o.encode() }}",
                  f"    t(\"{name}\", \"decode\") {{ _ = try {fmt}.decode([{numbers(decoded_bytes(c))}]); return [] }}", "}"]
    (dir / "main.swift").write_text("\n".join(lines) + "\n")
    swiftc = shutil.which("swiftc") or os.environ.get("SWIFTC") or "swiftc"
    return [[swiftc, "-module-cache-path", dir / "module_cache", "-o", dir / "main", dir / "main.swift", dir / "probe.swift"], [dir / "main"]]


def run_dart(dir, ebm):
    generate("dart", ebm, dir / "probe.dart")
    lines = ["import 'dart:typed_data';", "import 'probe.dart';", "Uint8List b(List<int> a) => Uint8List.fromList(a);",
             "void t(String name, String what, Uint8List Function() f) {", "  try {",
             "    print('CASE $name $what ok ${f().map((x) => x.toRadixString(16).padLeft(2, '0')).join()}');",
             "  } catch (e) {", "    print('CASE $name $what fail $e');", "  }", "}", "void main() {"]
    for c in cases("dart"):
        name, fmt, good, field, value = c[:5]
        lines += ["  {", f"    final o = {fmt}.decode(b([{numbers(good)}])).$1;",
                  "    " + assign("dart", field, value, place(field), "b([{}])", "o.data = o.data.sublist(0, 3)") + ";",
                  f"    t('{name}', 'unchecked', () => o.encodeWithoutChecks());", f"    t('{name}', 'encode', () => o.encode());",
                  f"    t('{name}', 'decode', () {{ {fmt}.decode(b([{numbers(decoded_bytes(c))}])); return b([]); }});", "  }"]
    lines.append("}")
    (dir / "main.dart").write_text("\n".join(lines) + "\n")
    dart = shutil.which("dart") or os.environ.get("DART") or "dart"
    return [[dart, "--suppress-analytics", "compile", "exe", "-o", dir / "main.exe", dir / "main.dart"], [dir / "main.exe"]]


def run_lua(dir, ebm):
    generate("lua", ebm, dir / "probe.lua")
    lines = ["local m = dofile('probe.lua')", "local function t(name, what, f)", "    local ok, r = pcall(f)",
             "    print('CASE ' .. name .. ' ' .. what .. (ok and ' ok ' or ' fail ') .. (ok and r:gsub('.', function(c) return ('%02x'):format(c:byte()) end) or tostring(r)))", "end"]
    for c in cases("lua"):
        name, fmt, good, field, value = c[:5]
        lines += ["do", f"    local o = m.{fmt}.decode(string.char({numbers(good)}))",
                  "    " + assign("lua", field, value, place(field, first=1), "string.char({})", "o.data = o.data:sub(1, -2)") if not is_byte_of_text(c) else f"    o.text = string.char({numbers(text_with(c))})",
                  f"    t('{name}', 'unchecked', function() return o:encode_without_checks() end)", f"    t('{name}', 'encode', function() return o:encode() end)",
                  f"    t('{name}', 'decode', function() m.{fmt}.decode(string.char({numbers(decoded_bytes(c))})); return '' end)", "end"]
    (dir / "main.lua").write_text("\n".join(lines) + "\n")
    return [[shutil.which("lua5.4") or shutil.which("lua") or os.environ.get("LUA") or "lua", "main.lua"]]


def run_php(dir, ebm):
    generate("php", ebm, dir / "probe.php")
    lines = ["<?php", "declare(strict_types=1);", "set_error_handler(function ($n, $m) { throw new \\ErrorException($m); });",
             "require __DIR__ . '/probe.php';", "function t(string $name, string $what, callable $f): void {",
             "    try {", "        $hex = \\bin2hex($f());", "        echo \"CASE $name $what ok $hex\\n\";",
             "    } catch (\\Throwable $e) {", "        echo \"CASE $name $what fail \", $e->getMessage(), \"\\n\";", "    }", "}"]
    for c in cases("php"):
        name, fmt, good, field, value = c[:5]
        lines += [f"$o = \\Brgen\\{fmt}::decode(\\hex2bin('{good}'));",
                  assign("php", field, value, place(field, member="->{}", obj="$o"), "\\pack('C*', {})", "$o->data = \\substr($o->data, 0, 3)") + ";" if not is_byte_of_text(c) else f"$o->text = \\pack('C*', {numbers(text_with(c))});",
                  f"t('{name}', 'unchecked', fn() => $o->encodeWithoutChecks());", f"t('{name}', 'encode', fn() => $o->encode());",
                  f"t('{name}', 'decode', function () {{ \\Brgen\\{fmt}::decode(\\hex2bin('{decoded_bytes(c)}')); return ''; }});"]
    (dir / "main.php").write_text("\n".join(lines) + "\n")
    return [[shutil.which("php") or os.environ.get("PHP") or "php", "main.php"]]


def run_elixir(dir, ebm):
    generate("elixir", ebm, dir / "probe.ex", "--module-name", "Probe")
    lines = ["t = fn name, what, result ->", "  case result do", "    {:ok, data} -> IO.puts(\"CASE #{name} #{what} ok #{Base.encode16(data, case: :lower)}\")",
             "    {:error, e} -> IO.puts(\"CASE #{name} #{what} fail #{e.message}\")", "  end", "end"]
    for c in cases("elixir"):
        name, fmt, good, field, value = c[:5]
        keys = parts(field)
        if value is SHORTER:
            change = "update_in(o.data, &binary_part(&1, 0, 3))"
        elif is_byte_of_text(c):
            change = f"%{{o | text: <<{numbers(text_with(c))}>>}}"
        elif len(keys) == 3:
            change = f"update_in(o.{keys[0]}, &List.update_at(&1, {keys[1]}, fn e -> %{{e | {keys[2]}: {value}}} end))"
        else:
            change = f"put_in(o.{field}, {'<<' + numbers(value) + '>>' if isinstance(value, bytes) else value})"
        lines += [f"{{:ok, o, _}} = Probe.{fmt}.decode(<<{numbers(good)}>>)", f"o = {change}",
                  f't.("{name}", "unchecked", Probe.{fmt}.encode_without_checks(o))', f't.("{name}", "encode", Probe.{fmt}.encode(o))',
                  f't.("{name}", "decode", with({{:ok, _, _}} <- Probe.{fmt}.decode(<<{numbers(decoded_bytes(c))}>>), do: {{:ok, ""}}))']
    (dir / "main.exs").write_text("\n".join(lines) + "\n")
    return [["elixirc", "-o", dir, dir / "probe.ex"], ["elixir", "-pa", dir, dir / "main.exs"]]


def setter(field: str, value: int, default: str, call: str) -> str:
    """the fields of a bit group are behind a setter in some languages"""
    return call.format(field, value) if field in ("version", "low") else default


def run_go(dir, ebm):
    generate("go", ebm, dir / "probe.go", "--package=main")
    (dir / "go.mod").write_text("module probe\n\ngo 1.21\n")
    lines = ["package main", 'import "fmt"', "func t(name string, what string, data []byte, err error) {",
             "\tif err != nil {", '\t\tfmt.Printf("CASE %s %s fail %v\\n", name, what, err)', "\t\treturn", "\t}",
             '\tfmt.Printf("CASE %s %s ok %x\\n", name, what, data)', "}", "func main() {"]
    camel = lambda field: ".".join(p[:1].upper() + p[1:] for p in field.split("."))
    for c in cases("go"):
        name, fmt, good, field, value = c[:5]
        change = setter(camel(field).lower(), value, assign("go", field, value, place(camel(field)), "[3]byte{{{}}}"), f"o.Set{camel(field)}({{1}})")
        lines += ["\t{", f"\t\to := &{fmt}{{}}", f"\t\tif err := o.DecodeExact([]byte{{{numbers(good)}}}); err != nil {{", "\t\t\tpanic(err)", "\t\t}", f"\t\t{change}",
                  "\t\tdata, err := o.AppendWithoutChecks(nil)", f'\t\tt("{name}", "unchecked", data, err)', "\t\tdata, err = o.Append(nil)", f'\t\tt("{name}", "encode", data, err)',
                  f'\t\tt("{name}", "decode", nil, (&{fmt}{{}}).DecodeExact([]byte{{{numbers(decoded_bytes(c))}}}))', "\t}"]
    lines.append("}")
    (dir / "main.go").write_text("\n".join(lines) + "\n")
    return [["env", f"GOCACHE={dir / 'gocache'}", "GOPROXY=off", "GOFLAGS=-mod=mod", "go", "build", "-o", dir / "main", "."], [dir / "main"]]


def run_rust(dir, ebm, lang="rust"):
    generate(lang, ebm, dir / "probe.rs")
    slices = lang == "rattle"
    lines = ["#![allow(warnings)]", "mod probe;", "fn hex(d: &[u8]) -> String { d.iter().map(|b| format!(\"{:02x}\", b)).collect() }",
             "fn t(name: &str, what: &str, r: Result<Vec<u8>, probe::Error>) {", "    match r {",
             "        Ok(d) => println!(\"CASE {} {} ok {}\", name, what, hex(&d)),", "        Err(e) => println!(\"CASE {} {} fail {:?}\", name, what, e),", "    }", "}",
             "fn main() {"]
    out = "let mut w = Vec::new();" if slices else "let mut w = std::io::Cursor::new(Vec::new());"
    done = "w" if slices else "w.into_inner()"
    read = (lambda o, hex: f"{o}.decode(&[{numbers(hex)}], &mut 0usize)") if slices else (lambda o, hex: f"{o}.decode(&mut std::io::Cursor::new(&[{numbers(hex, '{}u8')}][..]))")
    for c in cases(lang):
        name, fmt, good, field, value = c[:5]
        lines += ["    {", f"        let mut o = probe::{fmt}::default();", f"        {read('o', good)}.unwrap();",
                  "        " + setter(field, value, assign(lang, field, value, place(field), "[{}]"), "o.set_{}({}).unwrap()") + ";"]
        for what, fn in (("unchecked", "encode_without_checks"), ("encode", "encode")):
            lines.append(f"        {{ {out} let r = o.{fn}(&mut w); t(\"{name}\", \"{what}\", r.map(|_| {done})); }}")
        lines += [f"        t(\"{name}\", \"decode\", {read(f'probe::{fmt}::default()', decoded_bytes(c))}.map(|_| Vec::new()));", "    }"]
    lines.append("}")
    (dir / "main.rs").write_text("\n".join(lines) + "\n")
    return [["rustc", "--edition=2021", "-C", "debuginfo=0", "--cap-lints", "allow", "main.rs", "-o", "main"], [dir / "main"]]


def run_rattle(dir, ebm):
    return run_rust(dir, ebm, "rattle")


def run_zig(dir, ebm):
    generate("zig", ebm, dir / "probe.zig")
    lines = ['const std = @import("std");', 'const probe = @import("probe.zig");',
             "fn write(comptime f: anytype, o: anytype, w: anytype, a: std.mem.Allocator) !void {",
             '    if (comptime @typeInfo(@TypeOf(f)).@"fn".params.len == 3) { try f(o, w, a); } else { try f(o, w); }', "}",
             "fn t(name: []const u8, what: []const u8, comptime f: anytype, o: anytype, a: std.mem.Allocator) !void {",
             "    var out: std.ArrayList(u8) = .{};",
             '    if (write(f, o, out.writer(a), a)) |_| { std.debug.print("CASE {s} {s} ok {x}\\n", .{ name, what, out.items }); } else |e| { std.debug.print("CASE {s} {s} fail {}\\n", .{ name, what, e }); }', "}",
             "pub fn main() !void {", "    var arena = std.heap.ArenaAllocator.init(std.heap.page_allocator);", "    const a = arena.allocator();"]
    for c in cases("zig"):
        name, fmt, good, field, value = c[:5]
        lines += ["    {", f"        var o: probe.{fmt} = .{{}};", f"        var r = std.io.fixedBufferStream(&[_]u8{{ {numbers(good)} }});", "        try o.decode(r.reader(), a);",
                  "        " + assign("zig", field, value, place(field, index=".items[{}]"), ".{{ {} }}") + ";",
                  f'        try t("{name}", "unchecked", probe.{fmt}.encode_without_checks, &o, a);', f'        try t("{name}", "encode", probe.{fmt}.encode, &o, a);',
                  f"        var p: probe.{fmt} = .{{}};", f"        var s = std.io.fixedBufferStream(&[_]u8{{ {numbers(decoded_bytes(c))} }});",
                  f'        if (p.decode(s.reader(), a)) |_| {{ std.debug.print("CASE {name} decode ok \\n", .{{}}); }} else |e| {{ std.debug.print("CASE {name} decode fail {{}}\\n", .{{e}}); }}', "    }"]
    lines.append("}")
    (dir / "main.zig").write_text("\n".join(lines) + "\n")
    return [["zig", "build-exe", "main.zig", "--cache-dir", dir / "cache", "--global-cache-dir", dir / "cache"], [dir / "main"]]


def futils_include() -> str:
    futils = pl.Path(os.environ.get("FUTILS_DIR", "/opt/futils"))
    return str(next((p for p in (futils / "src" / "include", futils / "include") if p.is_dir()), futils))


def run_cpp(dir, ebm):
    generate("cpp", ebm, dir / "probe.hpp")
    lines = ["#include <cstdio>", "#include <cstdint>", "#include <array>", "#include <vector>", '#include "probe.hpp"',
             "using Bytes_ = std::vector<std::uint8_t>;", "void t(const char* name, const char* what, bool ok, ::futils::view::rvec data) {",
             '    std::printf("CASE %s %s %s ", name, what, ok ? "ok" : "fail");', "    if (ok) { for (auto c : data) { std::printf(\"%02x\", c); } }", '    std::printf("\\n");', "}",
             "template <class T> bool read(T& o, const Bytes_& b) { ::futils::binary::reader r{::futils::view::rvec(b.data(), b.size())}; return !o.decode(r); }",
             "template <class F> void write(const char* name, const char* what, F f) {", "    std::array<std::uint8_t, 64> buf{};",
             "    ::futils::binary::writer w{::futils::view::wvec(buf.data(), buf.size())};", "    auto err = f(w);", "    t(name, what, !err, w.written());", "}", "int main() {"]
    for c in cases("cpp"):
        name, fmt, good, field, value = c[:5]
        lines += ["    {", f"        ::{fmt} o{{}};", f"        if (!read(o, {{{numbers(good)}}})) {{ return 1; }}",
                  "        " + assign("cpp", field, value, place(field), "{{{}}}") + ";",
                  f'        write("{name}", "unchecked", [&](auto& w) {{ return o.encode_without_checks(w); }});', f'        write("{name}", "encode", [&](auto& w) {{ return o.encode(w); }});',
                  f"        ::{fmt} p{{}};", f'        t("{name}", "decode", read(p, {{{numbers(decoded_bytes(c))}}}), {{}});', "    }"]
    lines += ["    return 0;", "}"]
    (dir / "main.cpp").write_text("\n".join(lines) + "\n")
    return [["clang++", "-std=c++20", "-w", "-fsanitize=address,undefined", "-I", futils_include(), "main.cpp", "-o", "main"], [dir / "main"]]


def run_c(dir, ebm):
    generate("c", ebm, dir / "probe.h")
    lines = ["#include <stdio.h>", "#include <stdlib.h>", "#include <string.h>", "#include <stdbool.h>", '#include "probe.h"',
             "static char error[512];", "static void on_error(const char* msg) { snprintf(error, sizeof error, \"%s\", msg); }",
             "static int append(struct DecoderInput* self, VECTOR_OF(void)* v, const void* elem, size_t size, const char* type) {",
             "    (void)self; (void)type;", "    void* data = realloc(v->data, (v->size + 1) * size);", "    if (!data) { return -1; }",
             "    memcpy((char*)data + v->size * size, elem, size);", "    v->data = data; v->capacity = ++v->size;", "    return 0;", "}",
             "static int reserve(struct DecoderInput* self, VECTOR_OF(void)* v, size_t n, size_t size) {",
             "    (void)self;", "    if (n > v->capacity) { void* data = realloc(v->data, n * size); if (!data) { return -1; } v->data = data; v->capacity = n; }", "    return 0;", "}",
             "static int reserve_out(struct EncoderInput* self, VECTOR_OF(void)* v, size_t n, size_t size) { (void)self; return reserve(NULL, v, n, size); }",
             "static void release(FreeFunctionInput* self, VECTOR_OF(void)* v, size_t size) { (void)self; (void)v; (void)size; }",
             "static FreeFunctionInput free_input = {.free = release};",
             "static void t(const char* name, const char* what, int res, const uint8_t* data, size_t size) {",
             '    printf("CASE %s %s %s ", name, what, res == 0 ? "ok" : "fail");', "    if (res == 0) { for (size_t i = 0; i < size; i++) { printf(\"%02x\", data[i]); } } else { printf(\"%s\", error); }",
             '    printf("\\n");', "}", "int main(void) {"]
    stream = "{{.data = {0}, .data_end = {0} + sizeof {0}, .set_last_error = on_error, .append = append, .reserve = reserve, .free_input = &free_input}}"
    writer = "{.data = buf, .data_end = buf + sizeof buf, .set_last_error = on_error, .reserve = reserve_out, .free_input = &free_input}"
    for c in cases("c"):
        name, fmt, good, field, value = c[:5]
        change = f"memcpy(o.magic, \"{numbers(value, chr(92) + '{:03o}', '')}\", 3)" if isinstance(value, bytes) else \
            f"((uint8_t*)o.text.data)[{field[5:]}] = {value}" if is_byte_of_text(c) else \
            setter(field, value, f"{place(field, index='.data[{}]')} = {value}", f"{fmt}_set_{{}}(&o, {{}})")
        lines += ["    {", f"        uint8_t good[] = {{{numbers(good)}}}, bad[] = {{{numbers(decoded_bytes(c))}}}, buf[64];",
                  f"        {fmt} o, p;", f"        DecoderInput in = {stream.format('good')}, again = {stream.format('bad')};",
                  f"        if ({fmt}_decode(&o, &in) != 0) {{ return 1; }}", f"        {change};",
                  f"        EncoderInput a = {writer}, b = {writer};",
                  f"        {fmt} copy = o;  // encode may make fields again",
                  f'        int res = {fmt}_encode_without_checks(&o, &b); t("{name}", "unchecked", res, buf, b.offset);',
                  f'        res = {fmt}_encode(&copy, &a); t("{name}", "encode", res, buf, a.offset);',
                  f'        t("{name}", "decode", {fmt}_decode(&p, &again), buf, 0);', "    }"]
    lines += ["    return 0;", "}"]
    (dir / "main.c").write_text("\n".join(lines) + "\n")
    return [["clang", "-std=gnu17", "-w", "-fsanitize=address,undefined", "main.c", "-o", "main"], ["env", "ASAN_OPTIONS=detect_leaks=0", dir / "main"]]


def run_d(dir, ebm):
    generate("d", ebm, dir / "generated.d")
    lines = ["import std.stdio, std.format;", "import generated;", "void t(string name, string what, scope const(ubyte)[] delegate() f) {",
             '    try { auto b = f(); writefln("CASE %s %s ok %(%02x%)", name, what, b); } catch (Exception e) { writefln("CASE %s %s fail %s", name, what, e.msg); }', "}", "void main() {"]
    for c in cases("d"):
        name, fmt, good, field, value = c[:5]
        lines += ["    {", f"        ubyte[] good = [{numbers(good)}], bad = [{numbers(decoded_bytes(c))}];", f"        auto o = {fmt}.decode(good);",
                  "        " + assign("d", field, value, place("version_" if field == "version" else field), "[{}]") + ";",
                  f'        t("{name}", "unchecked", () => o.encodeWithoutChecks());', f'        t("{name}", "encode", () => o.encode());',
                  f'        t("{name}", "decode", () {{ {fmt}.decode(bad); return cast(const(ubyte)[]) null; }});', "    }"]
    lines.append("}")
    (dir / "main.d").write_text("\n".join(lines) + "\n")
    return [[shutil.which("ldc2") or os.environ.get("LDC2") or "ldc2", "-of=main", "-od=obj", "main.d", "generated.d"], [dir / "main"]]


def run_nim(dir, ebm):
    generate("nim", ebm, dir / "generated.nim")
    lines = ["import std/strutils", "import generated", "proc hex(b: seq[byte]): string =", "  for x in b: result.add(toHex(x).toLowerAscii)",
             "template t(name, what: string, body: untyped) =", "  try:", "    let r: seq[byte] = body", '    echo "CASE ", name, " ", what, " ok ", hex(r)',
             "  except CatchableError as e:", '    echo "CASE ", name, " ", what, " fail ", e.msg']
    for c in cases("nim"):
        name, fmt, good, field, value = c[:5]
        # ebm2nim adds X to a word of its own code
        lines += ["block:", f"  var o = {fmt}.decode(@[{numbers(good, '{}\'u8')}])[0]",
                  "  " + assign("nim", field, value, place({"low": "lowX"}.get(field, field.replace("items", "itemsX"))), "[byte {}]"),
                  f'  t("{name}", "unchecked"): o.encodeWithoutChecks()', f'  t("{name}", "encode"): o.encode()',
                  f'  t("{name}", "decode"):', f"    discard {fmt}.decode(@[{numbers(decoded_bytes(c), '{}\'u8')}])", "    newSeq[byte]()"]
    (dir / "main.nim").write_text("\n".join(lines) + "\n")
    nim = shutil.which("nim") or os.environ.get("NIM") or "nim"
    return [[nim, "c", "--hints:off", "--warnings:off", f"--nimcache:{dir / 'nimcache'}", f"-o:{dir / 'main'}", "main.nim"], [dir / "main"]]


def run_ocaml(dir, ebm):
    generate("ocaml", ebm, dir / "probe.ml")
    lines = ["let hex s = String.concat \"\" (List.map (fun c -> Printf.sprintf \"%02x\" (Char.code c)) (List.of_seq (String.to_seq s)))",
             "let t name what = function", "  | Ok s -> Printf.printf \"CASE %s %s ok %s\\n\" name what (hex s)",
             "  | Error e -> Printf.printf \"CASE %s %s fail %s\\n\" name what (Probe.Bgn.to_string e)", "let () ="]
    for c in cases("ocaml"):
        name, fmt, good, field, value = c[:5]
        mod = f"Probe.{fmt}"
        if value is SHORTER:
            change = f"o.{mod}.data <- Bytes.sub o.{mod}.data 0 3"
        elif isinstance(value, bytes):
            change = f"o.{mod}.{field} <- Bytes.of_string \"{numbers(value, chr(92) + 'x{:02x}', '')}\""
        elif is_byte_of_text(c):
            change = f"o.{mod}.text <- Bytes.of_string \"{numbers(text_with(c), chr(92) + 'x{:02x}', '')}\""
        else:
            keys = parts(field)
            first = f"o.{mod}.{keys[0]}"
            inner = first if len(keys) == 1 else f"{first}.Probe.{'Choice' if fmt == 'Reads' else 'Inner'}.{keys[1]}" if len(keys) == 2 else f"{first}.({keys[1]}).Probe.{'Any' if fmt == 'Anys' else 'Inner'}.{keys[2]}"
            change = f"{inner} <- {value}"
        string = lambda data: '"' + numbers(data, "\\x{:02x}", "") + '"'
        lines += [f"  let o, _ = {mod}.decode_exn {string(good)} in", f"  {change};", f'  t "{name}" "unchecked" ({mod}.encode_without_checks o);',
                  f'  t "{name}" "encode" ({mod}.encode o);', f'  t "{name}" "decode" (Result.map (fun _ -> "") ({mod}.decode {string(decoded_bytes(c))}));']
    lines.append("  ()")
    (dir / "main.ml").write_text("\n".join(lines) + "\n")
    return [["ocamlfind", "ocamlopt", "-w", "-a", "probe.ml", "main.ml", "-o", "main"], [dir / "main"]]


def run_odin(dir, ebm):
    (dir / "generated").mkdir()
    generate("odin", ebm, dir / "generated" / "generated.odin", "--package-name", "generated")
    lines = ["package main", 'import "core:fmt"', 'import g "./generated"', "t :: proc(name: string, what: string, data: []u8, err: g.Error) {",
             '\tif err != nil { fmt.printf("CASE %s %s fail %s\\n", name, what, g.error_text(err)); return }',
             '\tfmt.printf("CASE %s %s ok ", name, what)', '\tfor b in data { fmt.printf("%02x", b) }', "\tfmt.println()", "}", "main :: proc() {"]
    for c in cases("odin"):
        name, fmt, good, field, value = c[:5]
        lines += ["\t{", f"\t\to, _, _ := g.decode_{fmt}([]u8{{{numbers(good)}}})", "\t\t" + assign("odin", field, value, place(field), "{{{}}}"),
                  f"\t\tkept, _ := g.clone_{fmt}(o) // encode may make fields again", f"\t\tb, unchecked_err := g.encode_without_checks_{fmt}(&o)", f'\t\tt("{name}", "unchecked", b, unchecked_err)',
                  f"\t\ta, err := g.encode_{fmt}(&kept)", f'\t\tt("{name}", "encode", a, err)',
                  f"\t\t_, _, decode_err := g.decode_{fmt}([]u8{{{numbers(decoded_bytes(c))}}})", f'\t\tt("{name}", "decode", nil, decode_err)', "\t}"]
    lines.append("}")
    (dir / "main.odin").write_text("\n".join(lines) + "\n")
    return [[shutil.which("odin") or os.environ.get("ODIN") or "odin", "build", dir, f"-out:{dir / 'main'}"], [dir / "main"]]


def run_julia(dir, ebm):
    generate("julia", ebm, dir / "probe.jl")
    module = re.search(r"^module (\w+)", (dir / "probe.jl").read_text(), re.M)[1]
    lines = ['include("probe.jl")', "function t(f, name, what)", "    try", '        println("CASE ", name, " ", what, " ok ", bytes2hex(f()))',
             "    catch e", f"        e isa {module}.BgnError || rethrow()", '        println("CASE ", name, " ", what, " fail ", e.msg)', "    end", "end"]
    for c in cases("julia"):
        name, fmt, good, field, value = c[:5]
        lines += ["let", f"    o, _ = {module}.decode({module}.{fmt}, UInt8[{numbers(good)}])",
                  "    " + assign("julia", field, value, place(field, first=1), "UInt8[{}]", "o.data = o.data[1:3]"),
                  f'    t(() -> {module}.encode_without_checks(o), "{name}", "unchecked")', f'    t(() -> {module}.encode(o), "{name}", "encode")',
                  f'    t(() -> ({module}.decode({module}.{fmt}, UInt8[{numbers(decoded_bytes(c))}]); UInt8[]), "{name}", "decode")', "end"]
    (dir / "main.jl").write_text("\n".join(lines) + "\n")
    return [[shutil.which("julia") or os.environ.get("JULIA") or "julia", "--startup-file=no", "--history-file=no", "-O0", "main.jl"]]


def run_llvm(dir, ebm):
    generate("llvm", ebm, dir / "probe.ll")
    # a vector is {data, size, capacity}; the fields are set where the types of probe.ll have them
    lines = ["#include <stdint.h>", "#include <stdio.h>", "#include <stdbool.h>", "#include <string.h>", "typedef struct { uint8_t* data; size_t limit, offset; } Stream;",
             "typedef struct { void* data; int64_t size, capacity; } Vec;", "typedef struct { uint8_t v; } Inner;", "typedef struct { uint8_t x; } Assert, Own;",
             "typedef struct { uint8_t x, y; } Fixed;", "typedef struct { uint8_t magic[3], x; } Magic;", "typedef struct { uint8_t n; Vec data; } RawBytes, Words, Halves;",
             "typedef struct { uint8_t bits; } Bits;", "typedef struct { uint8_t a; Inner inner; } Outer;", "typedef struct { uint8_t n; Vec items; } Table;",
             "typedef struct { uint8_t n; Inner inner; uint8_t x; } Sub;", "typedef struct { uint8_t n; Vec data; uint8_t body; } Top;",
             "typedef struct { uint8_t x, sum; } Sum;", "typedef struct { Vec text; uint8_t mark[2], last; } Line;", "typedef struct { Vec text; uint8_t mark[4]; } Twice;",
             "typedef struct { Vec items; uint8_t mark, last; } Anys;", "typedef struct { uint8_t key; Vec text; uint8_t mark, last; } Masked;", "typedef struct { uint8_t kind, x; uint64_t storage[2]; } Arm;", "typedef struct { struct { uint8_t kind; uint64_t storage[2]; } inner; } Reads;", "bool Bits_set_version(Bits* o, uint8_t v);",
             "static void t(const char* name, const char* what, int res, const uint8_t* data, size_t size) {",
             '    printf("CASE %s %s %s ", name, what, res == 0 ? "ok" : "fail");', "    for (size_t i = 0; res == 0 && i < size; i++) { printf(\"%02x\", data[i]); }", '    printf("\\n");', "}"]
    lines += [f"int {fmt}_{fn}({fmt}* o, Stream* s);" for fmt in dict.fromkeys(c[1] for c in cases("llvm")) for fn in ("encode", "encode_without_checks", "decode")]
    lines.append("int main(void) {")
    for c in cases("llvm"):
        name, fmt, good, field, value = c[:5]
        change = f'memcpy(o.magic, "{numbers(value, chr(92) + '{:03o}', '')}", 3)' if isinstance(value, bytes) else f"((Inner*)o.items.data)[1].v = {value}" if field == "items.1.v" else \
            f"((uint8_t*)o.text.data)[{field[5:]}] = {value}" if is_byte_of_text(c) else \
            setter(field, value, f"{place(field)} = {value}", f"{fmt}_set_{{}}(&o, {{}})")
        lines += ["    {", f"        uint8_t good[] = {{{numbers(good)}}}, bad[] = {{{numbers(decoded_bytes(c))}}}, buf[64];", f"        static {fmt} o, copy, p;",
                  "        Stream in = {good, sizeof good, 0}, again = {bad, sizeof bad, 0}, a = {buf, sizeof buf, 0}, b = {buf, sizeof buf, 0};",
                  f"        if ({fmt}_decode(&o, &in) != 0) {{ return 1; }}", f"        {change};", "        copy = o;  // encode may make fields again",
                  f'        int res = {fmt}_encode_without_checks(&o, &b); t("{name}", "unchecked", res, buf, b.offset);', f'        res = {fmt}_encode(&copy, &a); t("{name}", "encode", res, buf, a.offset);',
                  f'        t("{name}", "decode", {fmt}_decode(&p, &again), buf, 0);', "    }"]
    lines += ["    return 0;", "}"]
    (dir / "main.c").write_text("\n".join(lines) + "\n")
    return [["clang", "-w", "-fsanitize=address", "main.c", "probe.ll", "-o", "main"], ["env", "ASAN_OPTIONS=detect_leaks=0", dir / "main"]]


def run_hike(dir, ebm):
    generate("hike", ebm, dir / "generated.hike")
    lines = ["package main", "func printf(format string, ...) int", "func ebmTestShow(name string, what string, res int, data []byte) {",
             "\tif res != 0 {", '\t\tprintf("CASE %s %s fail\\n", name, what)', "\t\treturn", "\t}", '\tprintf("CASE %s %s ok ", name, what)',
             "\tfor i := 0; i < len(data); i++ {", '\t\tprintf("%02x", int(data[i]))', "\t}", '\tprintf("\\n")', "}"]
    camel = lambda field: ".".join(p[:1].upper() + p[1:] for p in field.split("."))
    calls = []
    for i, c in enumerate(cases("hike")):
        name, fmt, good, field, value = c[:5]
        # an element of a slice is a copy
        change = [f"var e {'Any' if fmt == 'Anys' else 'Inner'}", f"e.V = uint8({value})", "o.Items[1] = e"] if field == "items.1.v" else [f"o.Magic[{k}] = uint8({b})" for k, b in enumerate(value)] if isinstance(value, bytes) else [f"{place(camel(field))} = uint8({value})"]
        fill = lambda var, data: [f"{var} := make([]byte, {len(bytes.fromhex(data))})"] + [f"{var}[{k}] = byte({b})" for k, b in enumerate(bytes.fromhex(data))]
        body = [*fill("good", good), *fill("bad", decoded_bytes(c)), "var in ebmDecoder = ebmNewDecoder(good)", "var again ebmDecoder = ebmNewDecoder(bad)", f"var o {fmt}", f"var p {fmt}",
                "if o.Decode(&in) != 0 {", "\treturn", "}", *change, "var b ebmEncoder = ebmNewEncoder()", "var a ebmEncoder = ebmNewEncoder()",
                "r := o.EncodeWithoutChecks(&b)", f'ebmTestShow("{name}", "unchecked", r, ebmEncoderBytes(&b))', "r = o.Encode(&a)", f'ebmTestShow("{name}", "encode", r, ebmEncoderBytes(&a))',
                "var none []byte", "r = p.Decode(&again)", f'ebmTestShow("{name}", "decode", r, none)']
        lines += [f"func ebmTestCase{i}() {{", *("\t" + line for line in body), "}"]
        calls.append(f"\tebmTestCase{i}()")
    lines += ["func main() int {", *calls, "\treturn 0", "}"]
    (dir / "main.hike").write_text("\n".join(lines) + "\n")
    hikec = os.environ.get("HIKEC") or shutil.which("hikec") or pl.Path(os.environ.get("HIKE_ROOT", EBMCG / "ebm2hike" / ".hike-lang")) / "hikec"
    return [[hikec, "build", "-o", "main", "generated.hike", "main.hike"], [dir / "main"]]


def run_ada(dir, ebm):
    generate("ada", ebm, dir / "probe.ada", "--package-name=Probe")
    lines = ["with Ada.Text_IO;", "with Bgn;", "with Probe;", "procedure Main is", "   use type Bgn.Bytes, Bgn.U8, Bgn.U16, Bgn.U64;",
             "   procedure T (Name, What : String; St : Bgn.Status; Data : Bgn.Bytes) is", "      Digit : constant String := \"0123456789abcdef\";", "   begin",
             "      Ada.Text_IO.Put (\"CASE \" & Name & \" \" & What & (if St.Ok then \" ok \" else \" fail \" & Bgn.Image (St)));", "      if St.Ok then",
             "         for B of Data loop", "            Ada.Text_IO.Put (Digit (Natural (B / 16) + 1) & Digit (Natural (B mod 16) + 1));", "         end loop;", "      end if;",
             "      Ada.Text_IO.New_Line;", "   end T;", "   None : constant Bgn.Bytes (1 .. 0) := (others => 0);", "begin"]
    data = lambda text: "(" + numbers(text, "{}", ", ") + ")" if len(text) > 2 else f"(1 => {int(text, 16)})"
    for c in cases("ada"):
        name, fmt, good, field, value = c[:5]
        if field == "items.1.v":
            inner = "Any" if fmt == "Anys" else "Inner"
            change = f"declare E : Probe.{inner} := Probe.{inner}_Vectors.Element (O.Items, 1); begin E.V := {value}; Probe.{inner}_Vectors.Replace (O.Items, 1, E); end;"
        elif is_byte_of_text(c):
            change = f"Bgn.Byte_Vectors.Clear (O.Text); Bgn.Byte_Vectors.Append (O.Text, Bgn.Bytes'({numbers(text_with(c))}));"
        elif isinstance(value, bytes):
            change = f"O.Magic := ({numbers(value)});"
        else:
            change = f"{place(field, obj='O')} := {value};"
        lines += ["   declare", f"      Good : constant Bgn.Bytes := {data(good)};", f"      Bad : constant Bgn.Bytes := {data(decoded_bytes(c))};",
                  "      In_1 : Bgn.Cursor := Bgn.Start (Good);", "      In_2 : Bgn.Cursor := Bgn.Start (Bad);", f"      O, P : Probe.{fmt};", "      A, B : Bgn.Byte_Vector;", "      St : Bgn.Status;",
                  "   begin", "      Probe.Decode (O, Good, In_1, St);", f"      {change}",
                  f"      Probe.Encode_Without_Checks (O, B, St); T (\"{name}\", \"unchecked\", St, Bgn.Byte_Vectors.To_Bytes (B));",
                  f"      Probe.Encode (O, A, St); T (\"{name}\", \"encode\", St, Bgn.Byte_Vectors.To_Bytes (A));",
                  f"      Probe.Decode (P, Bad, In_2, St); T (\"{name}\", \"decode\", St, None);", "   end;"]
    lines.append("end Main;")
    (dir / "main.adb").write_text("\n".join(lines) + "\n")
    return [["gnatchop", "-gnat2022", "-q", "-w", "probe.ada"], ["gnatmake", "-q", "-gnat2022", "-gnata", "-gnatws", "main.adb"], [dir / "main"]]


def run_systemverilog(dir, ebm):
    # a module that uses the package of the formats; the decode takes a BgnReader and must use all of it
    generate("systemverilog", ebm, dir / "probe.sv", "--package-name=probe")
    bytes_of = lambda data: "'{" + numbers(data, "8'd{}") + "}"
    lines = ["module main;", "    function automatic string hex(byte unsigned b[$]);", "        string s = \"\";",
             "        foreach (b[i]) s = {s, $sformatf(\"%02x\", b[i])};", "        return s;", "    endfunction",
             "    function automatic void t(string name, string what, probe::BgnError e, byte unsigned data[$]);",
             "        if (e != null) $display(\"CASE %s %s fail %s\", name, what, e.msg);",
             "        else $display(\"CASE %s %s ok %s\", name, what, hex(data));", "    endfunction",
             "    function automatic probe::BgnError exact(probe::BgnError e, probe::BgnReader r);",
             "        if (e == null && r.pos != longint'(r.data.size())) e = new(probe::BGN_INVALID, \"\", \"bytes are left\");",
             "        return e;", "    endfunction", "    initial begin"]
    for c in cases("systemverilog"):
        name, fmt, good, field, value = c[:5]
        lines += ["        begin", f"            automatic probe::{fmt} o = new;", f"            automatic probe::{fmt} d = new;",
                  "            automatic probe::BgnReader r = new;", "            automatic probe::BgnWriter w = new;", "            automatic probe::BgnError e;",
                  f"            r.data = {bytes_of(good)};", "            e = exact(o.decode(r), r);",
                  f'            if (e != null) $fatal(1, "{name}: %s", e.msg);',
                  "            " + assign("systemverilog", field, value, place(field), "'{{{}}}") + ";",
                  f'            t("{name}", "unchecked", o.encode_without_checks(w), w.data);',
                  "            w = new;", f'            t("{name}", "encode", o.encode(w), w.data);',
                  f"            r = new;", f"            r.data = {bytes_of(decoded_bytes(c))};",
                  f'            t("{name}", "decode", exact(d.decode(r), r), r.data);', "        end"]
    lines += ["        $finish(0);", "    end", "endmodule"]
    (dir / "main.sv").write_text("\n".join(lines) + "\n")
    return [["verilator", "--binary", "-j", "2", "-Wno-WIDTH", "-Wno-UNSIGNED", "-Wno-CMPCONST", "-Wno-SHORTREAL",
             "--top-module", "main", "--Mdir", dir / "obj", "-o", "main", "probe.sv", "main.sv"], [dir / "obj" / "main", "+verilator+quiet"]]


RUNNERS = {name.removeprefix("run_"): f for name, f in list(globals().items()) if name.startswith("run_")}


def check(lang: str, output: str) -> tuple:
    got = {}
    for line in output.splitlines():
        if line.startswith("CASE "):
            _, name, what, result, *text = line.split(" ", 4)
            got[name, what] = (result, text[0].strip() if text else "")
    fails = 0
    lines = []
    for name, _, _, _, _, encode, unchecked, reason in cases(lang):
        bad = []
        encode, unchecked = KNOWN.get((lang, name), (encode, unchecked))
        for what, want in (("encode", encode), ("unchecked", unchecked)):
            result, text = got.get((name, what), ("missing", ""))
            if result != ("fail" if want == FAIL else "ok") or (want != FAIL and text != want):
                bad.append(f"{what}: want {want}, got {result} {text}")
        if unchecked != FAIL and reason is not None:
            result, text = got.get((name, "decode"), ("missing", ""))
            if result != ("ok" if reason is GOOD else "fail"):
                bad.append(f"decode: got {result} {text}")
            elif reason is not GOOD and lang not in NO_TEXT and reason not in text.replace("::", ".") and \
                    NO_FIELD_AT_END.get(lang, reason) not in text:
                bad.append(f"decode: does not name {reason}: {text}")
        fails += bool(bad)
        lines.append(f"{lang:7} {name:12} {'PASS' if not bad else 'FAIL ' + '; '.join(bad)}")
    return fails == 0, "\n".join(lines)


def run(lang: str, dir: pl.Path, ebm: pl.Path) -> tuple:
    dir.mkdir()
    output = ""
    for command in RUNNERS[lang](dir, ebm):
        r = sp.run(command, cwd=dir, capture_output=True, text=True, errors="replace")
        output = r.stdout + r.stderr
        if r.returncode != 0:
            return False, f"== {lang}: {' '.join(map(str, command))} failed\n{output[:6000]}"
    return check(lang, output)


def main() -> int:
    global TOOLS, FLAGS, CASES
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(RUNNERS))
    parser.add_argument("-j", "--jobs", type=int, default=2, help="how many languages at the same time")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--ebmgen", help="the ebmgen to test (default: the one of --tools)")
    parser.add_argument("--tools", type=pl.Path, default=TOOLS, help="the directory of the tools (default: tool/)")
    parser.add_argument("--checks-off", action="store_true",
                        help="leave out the checks that have an option, and see that encode then writes what encode_without_checks writes")
    args = parser.parse_args()
    TOOLS = args.tools.resolve()
    if args.checks_off:
        FLAGS = ["--no-terminator-check", "--no-literal-check"]
        off = [c for c in CASES if c[0].startswith("mark_")]
        CASES = [(*c[:5], c[6], *c[6:]) for c in off] + [(*c[:5], c[2], *c[6:]) for c in CASES if c[0] == "magic"]
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="encode_without_checks_"))
    failed = []
    try:
        ebm = work / "probe.ebm"
        sp.run([args.ebmgen or TOOLS / "ebmgen", "-i", HERE / "probe.bgn", "-o", ebm, "--encode-without-checks"], check=True)
        languages = args.languages.split(",")
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            results = pool.map(lambda lang: run(lang, work / lang, ebm), languages)
            for lang, (passed, text) in zip(languages, results):
                print(text, flush=True)
                if not passed:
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
