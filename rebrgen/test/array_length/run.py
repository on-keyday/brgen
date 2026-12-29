#!/usr/bin/env python3
"""Checks that encode refuses an array of another length than its type says ([4]u8, [3]u16).

unictest only encodes what decode gave, where every array has the right length. This generates
probe.bgn for each language, sets the array `a` of one format to a short, a long and an empty
one, and encodes. The encode must fail, and must not have written any byte of the array.
The arrays of C, C++, Rust, Go, Zig, Hike, LLVM, Wuffs and Ada have their length in the type, so
there is nothing to check.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/array_length/run.py [-l python,ruby,ts,lua,php,dart,kotlin,java,scala,csharp,swift,elixir] [-j N] [--keep] [--ebmgen PATH]
"""

import argparse
import concurrent.futures
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent

# (format, the element of a, its length)
FORMATS = [("Bytes", "u8", 4), ("Numbers", "u16", 3), ("Floats", "f32", 2), ("Enums", "enum", 2),
           ("Items", "item", 2), ("Rows", "row", 2), ("Arm", "u8", 4), ("Counted", "u8", 2),
           ("OffBytes", "u8", 2), ("OffNumbers", "u16", 2), ("OffRows", "row", 2),
           ("Bits", "u16", 3)]


def cases():
    """(name, format, element, the lengths of a, the encode succeeds); the lengths are [n], or one for each row"""
    result = []
    for fmt, element, n in FORMATS:
        for label, length in (("exact", n), ("short", n - 1), ("long", n + 1), ("empty", 0)):
            result.append((f"{fmt}.{label}", fmt, element, [3] * length if element == "row" else [length], length == n))
    for label, length in (("short", 2), ("long", 4), ("empty", 0)):
        for fmt in ("Rows", "OffRows"):
            result.append((f"{fmt}.second_row_{label}", fmt, "row", [3, length], False))
    return result


# For each language: the head of the main file, an array of each element, one case, the end.
# `value(element, lengths)` gives the text of the array.
def array(lengths, element, one, open_, close, rows_open=None, rows_close=None):
    if element == "row":
        rows = [(open_("u8") + ", ".join([one["u8"]] * n) + close) for n in lengths]
        return (rows_open or open_("row")) + ", ".join(rows) + (rows_close or close)
    return open_(element) + ", ".join([one[element]] * lengths[0]) + close


def by_setter(fmt):
    """a of an arm, and an array with the length in another field, are behind a setter"""
    return fmt in ("Arm", "Counted")


def set_fields(fmt):
    """the fields to set after a, which sets n itself: (name, value)"""
    return [("n", 2)] if fmt == "Counted" else []


def assign(fmt, value, setter="o.set_a({})", field="o.a = {}", n="o.n = {}", end="; "):
    """the statements that set a, and n to the length that a should have"""
    lines = [(setter if by_setter(fmt) else field).format(value), *[n.format(v) for _, v in set_fields(fmt)]]
    return "".join(line + end for line in lines)


def main_python():
    one = {"u8": "1", "u16": "1", "f32": "1.0", "enum": "probe.Kind.one", "item": "probe.Item()"}
    lines = ["import io", "import probe", "def t(name, o):", "    b = io.BytesIO()", "    try:", "        o.encode(b)",
             "        print('CASE', name, 'ok')", "    except Exception as e:", "        print('CASE', name, 'fail', len(b.getvalue()), type(e).__name__, e)"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: "bytearray([" if e == "u8" else "[", "])" if element in ("u8", "row") else "]", "[", "]")
        lines += [f"o = probe.{fmt}()", assign(fmt, a, "o.set_a({})" if fmt == "Counted" else "o.a = {}"), f"t('{name}', o)"]
    return "probe.py", {"main.py": lines}, [[sys.executable, "main.py"]]


def main_ruby():
    one = {"u8": "1", "u16": "1", "f32": "1.0", "enum": "1", "item": "Item.new"}
    lines = ["require_relative 'probe'", "require 'stringio'", "def t(name, o)", "  b = StringIO.new", "  begin", "    o.encode(b)",
             "    puts \"CASE #{name} ok\"", "  rescue => e", "    puts \"CASE #{name} fail #{b.string.bytesize} #{e.class} #{e.message}\"", "  end", "end"]
    for name, fmt, element, lengths, _ in cases():
        lines += [f"o = {fmt}.new", assign(fmt, array(lengths, element, one, lambda e: '[', ']')), f"t('{name}', o)"]
    return "probe.rb", {"main.rb": lines}, [["ruby", "main.rb"]]


def main_ts():
    one = {"u8": "1", "u16": "1", "f32": "1", "enum": "1", "item": "{x: 1, y: 1}"}
    lines = ["import * as m from './probe.ts';", "function t(name: string, encode: any, o: any) {",
             "    const w = { view: new DataView(new ArrayBuffer(64)), offset: 0 };",
             "    try {", "        encode(w, o);", "        console.log(`CASE ${name} ok`);",
             "    } catch (e) {", "        console.log(`CASE ${name} fail ${w.offset} ${e}`);", "    }", "}"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: "new Uint8Array([" if e == "u8" else "[", "])" if element in ("u8", "row") else "]", "[", "]")
        lines.append(f"{{ const o: any = m.{fmt}_decode({{ view: new DataView(new ArrayBuffer(64)), offset: 0 }}); "
                     + assign(fmt, a, f"m.{fmt}_set_a(o, {{}})") + f"t('{name}', m.{fmt}_encode, o); }}")
    return "probe.ts", {"main.ts": lines, "package.json": ['{"type": "module"}']}, [["node", "main.ts"]]


def main_lua():
    one = {"u8": "1", "u16": "1", "f32": "1.0", "enum": "1", "item": "m.Item.new()"}
    lines = ["local m = dofile('probe.lua')", "local function t(name, o)", "    local ok, e = pcall(o.encode, o)",
             "    print('CASE ' .. name .. (ok and ' ok' or (' fail ? ' .. tostring(e))))", "end"]
    for name, fmt, element, lengths, _ in cases():
        text = lambda n: "string.rep('\\1', %d)" % n
        a = text(lengths[0]) if element == "u8" and lengths else "{" + ", ".join(text(n) for n in lengths) + "}" if element == "row" else array(lengths, element, one, lambda e: "{", "}")
        lines.append(f"do local o = m.{fmt}.new(); " + assign(fmt, a, "o:set_a({})") + f"t('{name}', o) end")
    lua = shutil.which("lua5.4") or shutil.which("lua") or os.environ.get("LUA") or "lua"
    return "probe.lua", {"main.lua": lines}, [[lua, "main.lua"]]


def main_php():
    one = {"u8": "1", "u16": "1", "f32": "1.0", "enum": "\\Brgen\\Kind::one", "item": "new \\Brgen\\Item()"}
    lines = ["<?php", "declare(strict_types=1);", "require __DIR__ . '/probe.php';", "function t(string $name, object $o): void {",
             "    try {", "        $o->encode();", "        echo \"CASE $name ok\\n\";",
             "    } catch (\\Throwable $e) {", "        echo \"CASE $name fail ? \", get_class($e), ' ', $e->getMessage(), \"\\n\";", "    }", "}"]
    for name, fmt, element, lengths, _ in cases():
        text = lambda n: "str_repeat(\"\\1\", %d)" % n
        a = text(lengths[0]) if element == "u8" else "[" + ", ".join(text(n) for n in lengths) + "]" if element == "row" else array(lengths, element, one, lambda e: "[", "]")
        lines.append(f"$o = new \\Brgen\\{fmt}(); " + assign(fmt, a, "$o->set_a({})", "$o->a = {}", "$o->n = {}") + f"t('{name}', $o);")
    return "probe.php", {"main.php": lines}, [[shutil.which("php") or os.environ.get("PHP") or "php", "main.php"]]


def main_dart():
    one = {"u8": "1", "u16": "1", "f32": "1.0", "enum": "Kind.one", "item": "Item()"}
    types = {"u8": "Uint8List.fromList([", "u16": "<int>[", "f32": "<double>[", "enum": "<Kind>[", "item": "<Item>["}
    lines = ["import 'dart:typed_data';", "import 'probe.dart';", "void t(String name, Object Function() body) {",
             "  try {", "    body();", "    print('CASE $name ok');", "  } catch (e) {", "    print('CASE $name fail ? $e');", "  }", "}", "void main() {"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: types[e], "])" if element in ("u8", "row") else "]", "<Uint8List>[", "]")
        lines.append(f"  t('{name}', () {{ final o = {fmt}(); " + assign(fmt, a) + "return o.encode(); });")
    dart = shutil.which("dart") or os.environ.get("DART") or "dart"
    return "probe.dart", {"main.dart": [*lines, "}"]}, [[dart, "--suppress-analytics", "compile", "exe", "-o", "main.exe", "main.dart"], ["./main.exe"]]


def main_kotlin():
    one = {"u8": "1", "u16": "1u", "f32": "1.0f", "enum": "Kind.one", "item": "Item()"}
    types = {"u8": "byteArrayOf(", "u16": "mutableListOf<UShort>(", "f32": "mutableListOf<Float>(", "enum": "mutableListOf<Kind>(", "item": "mutableListOf<Item>("}
    lines = ["fun t(name: String, body: () -> ByteArray) {", "    try {", "        body()", '        println("CASE $name ok")',
             "    } catch (e: Exception) {", '        println("CASE $name fail ? $e")', "    }", "}", "fun main() {"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: types[e], ")", "mutableListOf<ByteArray>(")
        lines.append(f'    t("{name}") {{ val o = {fmt}(); ' + assign(fmt, a, n="o.n = {}u") + "o.encode() }")
    kotlinc = shutil.which("kotlinc") or os.environ.get("KOTLINC") or "kotlinc"
    return "probe.kt", {"main.kt": [*lines, "}"]}, [[kotlinc, "-nowarn", "-include-runtime", "-d", "main.jar", "main.kt", "probe.kt"], ["java", "-jar", "main.jar"]]


def main_java():
    one = {"u8": "1", "u16": "1", "f32": "1.0f", "enum": "1", "item": "new BgnGenerated.Item()"}
    types = {"u8": "new byte[] {", "u16": "new int[] {", "f32": "new float[] {", "item": "new BgnGenerated.Item[] {", "enum": "new int[] {"}
    lines = ["public class Main {", "    interface Body { void run(java.io.ByteArrayOutputStream out); }", "    static void t(String name, Body body) {",
             "        var out = new java.io.ByteArrayOutputStream();", "        try {", "            body.run(out);", "            System.out.println(\"CASE \" + name + \" ok\");",
             "        } catch (Exception e) {", "            System.out.println(\"CASE \" + name + \" fail \" + out.size() + \" \" + e);", "        }", "    }",
             "    public static void main(String[] args) {"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: types[e], "}", "new byte[][] {")
        lines.append(f"        t(\"{name}\", (out) -> {{ var o = new BgnGenerated.{fmt}(); " + assign(fmt, a, "o.a({})") + "o.encode(out); });")
    return "BgnGenerated.java", {"Main.java": [*lines, "    }", "}"]}, [["javac", "BgnGenerated.java", "Main.java"], ["java", "-cp", ".", "Main"]]


def main_scala():
    one = {"u8": "1.toByte", "u16": "1", "f32": "1.0f", "enum": "1", "item": "new BgnGenerated.Item()"}
    types = {"u8": "Array[Byte](", "u16": "Array[Int](", "f32": "Array[Float](", "item": "Array[BgnGenerated.Item](", "enum": "Array[Int]("}
    lines = ["object Main {", "  def t(name: String, encode: () => Unit): Unit = {", "    try {", "      encode()", "      println(\"CASE \" + name + \" ok\")",
             "    } catch {", "      case e: Throwable => println(\"CASE \" + name + \" fail ? \" + e)", "    }", "  }", "  def main(args: Array[String]): Unit = {"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: types[e], ")", "Array[Array[Byte]](")
        lines.append(f"    t(\"{name}\", () => {{ val o = new BgnGenerated.{fmt}(); " + assign(fmt, a, "o.a({})") + "o.encode(new BgnGenerated.BgnOutput()) })")
    scala_cli = os.environ.get("SCALA_CLI") or shutil.which("scala-cli") or "scala-cli"
    return "probe.scala", {"Main.scala": [*lines, "  }", "}"]}, [[scala_cli, "--power", "run", "--server=false", ".", "--main-class", "Main"]]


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
</Project>"""


def main_csharp():
    one = {"u8": "1", "u16": "1", "f32": "1.0f", "enum": "1", "item": "new BgnGenerated.Item()"}
    types = {"u8": "new byte[] {", "u16": "new uint[] {", "f32": "new float[] {", "item": "new BgnGenerated.Item[] {", "enum": "new uint[] {"}
    lines = ["public class Program {", "    static void T(string name, System.Action<System.IO.MemoryStream> body) {", "        var o = new System.IO.MemoryStream();",
             "        try {", "            body(o);", "            System.Console.WriteLine(\"CASE \" + name + \" ok\");", "        } catch (System.Exception e) {",
             "            System.Console.WriteLine(\"CASE \" + name + \" fail \" + o.Length + \" \" + e.GetType().Name + \" \" + e.Message);", "        }", "    }", "    public static int Main(string[] args) {"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: types[e], "}", "new byte[][] {")
        lines.append(f"        T(\"{name}\", (s) => {{ var o = new BgnGenerated.{fmt}(); " + assign(fmt, a) + "o.encode(s); });")
    return "BgnGenerated.cs", {"Program.cs": [*lines, "        return 0;", "    }", "}"], "probe.csproj": CSPROJ.splitlines()}, [["dotnet", "build", "-nologo", "-v", "quiet", "-o", "out"], ["dotnet", "out/probe.dll"]]


def main_swift():
    one = {"u8": "1", "u16": "1", "f32": "1", "enum": "Kind(rawValue: 1)", "item": "Item()"}
    types = {"u8": "[UInt8]([", "u16": "[UInt16]([", "f32": "[Float]([", "enum": "[Kind]([", "item": "[Item](["}
    lines = ["func t(_ name: String, _ body: () throws -> [UInt8]) {", "    do {", "        _ = try body()", '        print("CASE \\(name) ok")',
             "    } catch {", '        print("CASE \\(name) fail ? \\(error)")', "    }", "}"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: types[e], "])", "[[UInt8]]([")
        lines.append(f't("{name}") {{ let o = {fmt}(); ' + assign(fmt, a, "_ = try o.set_a({})") + "return try o.encode() }")
    return "probe.swift", {"main.swift": lines}, [["swiftc", "-module-cache-path", "module_cache", "-o", "main", "main.swift", "probe.swift"], ["./main"]]


def main_elixir():
    one = {"u8": "1", "u16": "1", "f32": "1.0", "enum": ":one", "item": "Probe.Item.new()"}
    lines = ["t = fn name, module, change ->", "  case module.encode(change.(module.new())) do",
             "    {:ok, _} -> IO.puts(\"CASE #{name} ok\")",
             "    {:error, kind, message} -> IO.puts(\"CASE #{name} fail ? #{kind}: #{message}\")", "  end", "end"]
    for name, fmt, element, lengths, _ in cases():
        a = array(lengths, element, one, lambda e: "<<" if e == "u8" else "[", ">>" if element in ("u8", "row") else "]", "[", "]")
        if fmt == "Counted":
            a += ", n: 2"
        change = f"Probe.{fmt}.set_a(o, {a})" if fmt == "Arm" else f"%{{o | a: {a}}}"
        lines.append(f't.("{name}", Probe.{fmt}, fn o -> {change} end)')
    return "probe.ex", {"main.exs": lines}, [["elixirc", "probe.ex"], ["elixir", "main.exs"]]


GENERATOR_OPTIONS = {"elixir": ["--module-name", "Probe"]}
MAINS = {"python": main_python, "ruby": main_ruby, "ts": main_ts, "lua": main_lua, "php": main_php, "dart": main_dart,
         "kotlin": main_kotlin, "java": main_java, "scala": main_scala, "csharp": main_csharp, "swift": main_swift, "elixir": main_elixir}


def run(lang: str, work: pl.Path, ebm: pl.Path):
    dir = work / lang
    dir.mkdir()
    source, files, commands = MAINS[lang]()
    generated = sp.run([WORK_DIR / "tool" / f"ebm2{lang}", "-i", ebm, *GENERATOR_OPTIONS.get(lang, [])], check=True, capture_output=True).stdout
    (dir / source).write_bytes(generated)
    for name, lines in files.items():
        (dir / name).write_text("\n".join(lines) + "\n")
    for command in commands:
        r = sp.run(command, cwd=dir, capture_output=True, text=True)
        if r.returncode != 0:
            return [f"== {lang}: {' '.join(command)} failed\n{r.stdout[-3000:]}{r.stderr[-3000:]}"], 1
    got = {}
    for line in r.stdout.splitlines():
        if line.startswith("CASE "):
            parts = line.split(" ", 4)
            got[parts[1]] = (parts[2] == "ok", parts[3] if len(parts) > 3 else "", parts[4] if len(parts) > 4 else "")
    lines, fails = [], 0
    for name, fmt, _, _, ok in cases():
        passed = name in got and got[name][0] == ok
        written = got[name][1] if name in got else ""
        if passed and not ok and written.isdigit():
            # nothing of the array: only the fields before it (kind of Arm, n of Counted), and the rows before the wrong one
            passed = int(written) <= (1 if fmt in ("Arm", "Counted") else 3 if "second_row" in name else 0)
        fails += not passed
        shown = "-" if name not in got else "ok" if got[name][0] else f"fail, {written} written"
        lines.append(f"{lang:7} {name:22} want={'ok' if ok else 'fail':4} got={shown:16} {'PASS' if passed else 'FAIL'} {got[name][2][:70] if name in got else ''}")
    return lines, fails


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(MAINS))
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--ebmgen", default=str(WORK_DIR / "tool" / "ebmgen"), help="the ebmgen to test (default: tool/ebmgen)")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="array_length_"))
    failed = []
    try:
        ebm = work / "probe.ebm"
        sp.run([args.ebmgen, "-i", HERE / "probe.bgn", "-o", ebm], check=True, capture_output=True)
        languages = args.languages.split(",")
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for lang, (lines, fails) in zip(languages, pool.map(lambda lang: run(lang, work, ebm), languages)):
                print("\n".join(lines))
                if fails:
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
