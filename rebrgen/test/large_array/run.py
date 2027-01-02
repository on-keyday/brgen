#!/usr/bin/env python3
"""Measures how long decode and encode take for large arrays, and checks that they grow with the size only.

An array that decode fills one element at a time must not be copied for each element. Every format of
probe.bgn is decoded and encoded again with 16 KiB and with 1 MiB. The encoded bytes must be the input, and
64 times the bytes may not take more than --ratio times as long (short times are not compared). Kept is small:
its loops append to an array that has elements already, or use the array before the loop ends.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/large_array/run.py [-l ts,java,...] [--size BYTES] [--timeout SECONDS] [--tool-dir DIR] [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
FORMATS = ["Mapped", "Text", "Marked", "Numbers", "Rest", "Items", "Kept"]


def data(fmt, size):
    if fmt == "Kept":
        return bytes([3, 1, 0, 2, 5, 15, 6])
    body = bytes(i % 255 + 1 for i in range(size))
    return {"Mapped": size.to_bytes(4, "big") + body, "Text": body + b"\0", "Marked": body + b"\0\0", "Rest": body}.get(
        fmt, (size // 2).to_bytes(4, "big") + body)


def tool(*names):
    for name in names:
        found = shutil.which(name) or os.environ.get(name.upper().replace("-", "_"))
        if found:
            return found
    return names[0]


# Each main takes the name of a format and a file, and prints "decode_ms encode_ms ok|DIFFERENT"
def python():
    return "p.py", {"main.py": """import io, sys, time, p
b = open(sys.argv[2], 'rb').read()
o = getattr(p, sys.argv[1])()
t = time.perf_counter(); o.decode(io.BytesIO(b)); u = time.perf_counter()
w = io.BytesIO(); o.encode(w); v = time.perf_counter()
print(int((u - t) * 1000), int((v - u) * 1000), 'ok' if w.getvalue() == b else 'DIFFERENT')
"""}, [], [sys.executable, "main.py"]


def ruby():
    return "p.rb", {"main.rb": """require_relative 'p'
require 'stringio'
b = File.binread(ARGV[1])
o = Object.const_get(ARGV[0]).new
c = -> { Process.clock_gettime(Process::CLOCK_MONOTONIC) }
t = c.(); o.decode(StringIO.new(b)); u = c.()
w = StringIO.new(String.new(encoding: 'BINARY')); o.encode(w); v = c.()
puts "#{((u - t) * 1000).to_i} #{((v - u) * 1000).to_i} #{w.string.b == b ? 'ok' : 'DIFFERENT'}"
"""}, [], ["ruby", "main.rb"]


def ts():
    return "p.ts", {"package.json": '{"type": "module"}', "main.ts": """import * as m from './p.ts';
import { readFileSync } from 'node:fs';
const b = readFileSync(process.argv[3]); const f = process.argv[2];
const t = performance.now(); const o = (m as any)[f + '_decode']({ view: new DataView(b.buffer, b.byteOffset, b.length), offset: 0 });
const u = performance.now(); const out = new Uint8Array(b.length);
(m as any)[f + '_encode']({ view: new DataView(out.buffer), offset: 0 }, o); const v = performance.now();
console.log(Math.round(u - t), Math.round(v - u), Buffer.compare(b, out) === 0 ? 'ok' : 'DIFFERENT');
"""}, [], ["node", "--no-warnings", "main.ts"]


def lua():
    return "p.lua", {"main.lua": """local m = dofile('p.lua')
local h = io.open(arg[2], 'rb'); local b = h:read('a'); h:close()
local t = os.clock(); local o = m[arg[1]].decode(b); local u = os.clock(); local w = o:encode(); local v = os.clock()
print(string.format('%d %d %s', (u - t) * 1000 // 1, (v - u) * 1000 // 1, w == b and 'ok' or 'DIFFERENT'))
"""}, [], [tool("lua5.4", "lua"), "main.lua"]


def php():
    return "p.php", {"main.php": """<?php
declare(strict_types=1);
ini_set('memory_limit', '1G');
require __DIR__ . '/p.php';
$b = file_get_contents($argv[2]); $c = '\\\\Brgen\\\\' . $argv[1];
$t = hrtime(true); $r = $c::decode($b); $o = is_array($r) ? $r[0] : $r; $u = hrtime(true); $w = $o->encode(); $v = hrtime(true);
echo intdiv($u - $t, 1000000), ' ', intdiv($v - $u, 1000000), ' ', $w === $b ? 'ok' : 'DIFFERENT', "\\n";
"""}, [], [tool("php"), "main.php"]


def dart():
    cases = "".join(f"    case '{f}': o = {f}.decode(b).$1;\n" for f in FORMATS)
    return "p.dart", {"main.dart": f"""import 'dart:io';
import 'p.dart';
void main(List<String> args) {{
  final b = File(args[1]).readAsBytesSync();
  final dynamic o; final s = Stopwatch()..start();
  switch (args[0]) {{
{cases}    default: exit(1);
  }}
  final u = s.elapsedMilliseconds; final w = o.encode(); final v = s.elapsedMilliseconds;
  var same = w.length == b.length;
  for (var i = 0; same && i < b.length; i++) {{ same = w[i] == b[i]; }}
  print('$u ${{v - u}} ${{same ? 'ok' : 'DIFFERENT'}}');
}}
"""}, [[tool("dart"), "--suppress-analytics", "compile", "exe", "-o", "main.exe", "main.dart"]], ["./main.exe"]


def kotlin():
    cases = "".join(f'        "{f}" -> {{ val o = {f}.decode(b).first; u = System.nanoTime(); o.encode() }}\n' for f in FORMATS)
    return "p.kt", {"main.kt": f"""fun main(args: Array<String>) {{
    val b = java.io.File(args[1]).readBytes()
    val t = System.nanoTime(); var u = 0L
    val w = when (args[0]) {{
{cases}        else -> ByteArray(0)
    }}
    val v = System.nanoTime()
    println("${{(u - t) / 1000000}} ${{(v - u) / 1000000}} ${{if (w.contentEquals(b)) "ok" else "DIFFERENT"}}")
}}
"""}, [[tool("kotlinc"), "-nowarn", "-include-runtime", "-d", "main.jar", "main.kt", "p.kt"]], ["java", "-jar", "main.jar"]


def java():
    cases = "".join(f'            case "{f}": {{ var o = new BgnGenerated.{f}(); o.decode(in); u = System.nanoTime(); o.encode(out); break; }}\n' for f in FORMATS)
    return "BgnGenerated.java", {"Main.java": f"""public class Main {{
    public static void main(String[] args) throws Exception {{
        byte[] b = java.nio.file.Files.readAllBytes(java.nio.file.Path.of(args[1]));
        var in = new java.io.ByteArrayInputStream(b); var out = new java.io.ByteArrayOutputStream();
        long t = System.nanoTime(), u = 0;
        switch (args[0]) {{
{cases}        }}
        long v = System.nanoTime();
        System.out.println((u - t) / 1000000 + " " + (v - u) / 1000000 + " " + (java.util.Arrays.equals(b, out.toByteArray()) ? "ok" : "DIFFERENT"));
    }}
}}
"""}, [["javac", "BgnGenerated.java", "Main.java"]], ["java", "-cp", ".", "Main"]


def scala():
    cases = "".join(f'      case "{f}" => {{ val o = new BgnGenerated.{f}(); o.decode(new BgnGenerated.BgnInput(b)); u = System.nanoTime(); o.encode(out) }}\n' for f in FORMATS)
    return "p.scala", {"Main.scala": f"""object Main {{
  def main(args: Array[String]): Unit = {{
    val b = java.nio.file.Files.readAllBytes(java.nio.file.Path.of(args(1)))
    val out = new BgnGenerated.BgnOutput()
    val t = System.nanoTime(); var u = 0L
    args(0) match {{
{cases}    }}
    val v = System.nanoTime()
    println(s"${{(u - t) / 1000000}} ${{(v - u) / 1000000}} ${{if (java.util.Arrays.equals(b, out.toBytes())) "ok" else "DIFFERENT"}}")
  }}
}}
"""}, [[tool("scala-cli"), "--power", "package", "--server=false", "--assembly", ".", "-o", "main.jar", "--main-class", "Main"]], ["java", "-jar", "main.jar"]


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


def csharp():
    cases = "".join(f'            case "{f}": {{ var o = new BgnGenerated.{f}(); o.decode(i); u = s.ElapsedMilliseconds; o.encode(w); break; }}\n' for f in FORMATS)
    return "BgnGenerated.cs", {"probe.csproj": CSPROJ, "Program.cs": f"""public class Program {{
    public static int Main(string[] args) {{
        var b = System.IO.File.ReadAllBytes(args[1]);
        var i = new System.IO.MemoryStream(b); var w = new System.IO.MemoryStream();
        var s = System.Diagnostics.Stopwatch.StartNew(); long u = 0;
        switch (args[0]) {{
{cases}        }}
        long v = s.ElapsedMilliseconds;
        System.Console.WriteLine(u + " " + (v - u) + " " + (System.Linq.Enumerable.SequenceEqual(b, w.ToArray()) ? "ok" : "DIFFERENT"));
        return 0;
    }}
}}
"""}, [["dotnet", "build", "-nologo", "-v", "quiet", "-c", "Release", "-o", "out", "-p:UseSharedCompilation=false", "--disable-build-servers"]], ["dotnet", "out/probe.dll"]


def swift():
    cases = "".join(f'case "{f}": let (o, _) = try {f}.decode(b); u = clock(); w = try o.encode()\n' for f in FORMATS)
    return "p.swift", {"main.swift": f"""import Foundation
let b = [UInt8](try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[2])))
var w: [UInt8] = []
let t = clock(); var u = t
switch CommandLine.arguments[1] {{
{cases}default: break
}}
let v = clock()
print("\\((u - t) / 1000) \\((v - u) / 1000) \\(w == b ? "ok" : "DIFFERENT")")
"""}, [[tool("swiftc"), "-O", "-module-cache-path", "module_cache", "-o", "main", "main.swift", "p.swift"]], ["./main"]


def go():
    cases = "".join(f'\tcase "{f}":\n\t\to = &{f}{{}}\n' for f in FORMATS)
    return "p.go", {"go.mod": "module probe\n\ngo 1.21\n", "main.go": f"""package main

import ("bytes"; "fmt"; "os"; "time")

type format interface {{ DecodeExact([]byte) error; Append([]byte) ([]byte, error) }}

func main() {{
	b, _ := os.ReadFile(os.Args[2])
	var o format
	switch os.Args[1] {{
{cases}	}}
	t := time.Now()
	if err := o.DecodeExact(b); err != nil {{ panic(err) }}
	u := time.Now()
	w, err := o.Append(nil)
	if err != nil {{ panic(err) }}
	v := time.Now()
	r := "DIFFERENT"
	if bytes.Equal(b, w) {{ r = "ok" }}
	fmt.Println(u.Sub(t).Milliseconds(), v.Sub(u).Milliseconds(), r)
}}
"""}, [["go", "build", "-o", "main", "."]], ["./main"]


def elixir():
    return "probe.ex", {"main.exs": """[format, path] = System.argv()
b = File.read!(path)
m = Module.concat(Probe, format)
clock = fn -> elem(:erlang.statistics(:runtime), 0) end
t = clock.()
{:ok, o, _} = m.decode(b)
u = clock.()
{:ok, w} = m.encode(o)
v = clock.()
IO.puts("#{u - t} #{v - u} #{if IO.iodata_to_binary(w) == b, do: "ok", else: "DIFFERENT"}")
"""}, [["elixirc", "probe.ex"]], ["elixir", "main.exs"]


def nim():
    cases = "".join(f'of "{f}":\n  t = getMonoTime(); let (o, _) = {f}.decode(b); u = getMonoTime(); w = o.encode(); v = getMonoTime()\n' for f in FORMATS)
    return "p.nim", {"main.nim": f"""import std/[os, monotimes, times]
import p
let b = readFile(paramStr(2))
var w: seq[byte]
var t, u, v: MonoTime
case paramStr(1)
{cases}else: quit(2)
var s = newString(w.len)
for i, x in w: s[i] = char(x)
echo (u - t).inMilliseconds, " ", (v - u).inMilliseconds, " ", (if s == b: "ok" else: "DIFFERENT")
"""}, [[tool("nim"), "c", "-d:release", "--hints:off", "--warnings:off", "--nimcache:nimcache", "-o:main", "main.nim"]], ["./main"]


def d():
    cases = "".join(f'case "{f}":\n        t = MonoTime.currTime; auto o{i} = {f}.decode(b); u = MonoTime.currTime; w = o{i}.encode(); v = MonoTime.currTime;\n        break;\n' for i, f in enumerate(FORMATS))
    return "p.d", {"main.d": f"""import std.file : read;
import std.stdio : writeln;
import core.stdc.stdlib : exit;
import core.time : MonoTime;
import p;

void main(string[] args) {{
    auto b = cast(const(ubyte)[]) read(args[2]);
    ubyte[] w;
    MonoTime t, u, v;
    switch (args[1]) {{
    {cases}    default:
        exit(2);
    }}
    writeln((u - t).total!"msecs", " ", (v - u).total!"msecs", " ", w == b ? "ok" : "DIFFERENT");
}}
"""}, [[tool("ldc2"), "-O", "-release", "-of=main", "main.d", "p.d"]], ["./main"]


def odin():
    cases = "".join(f'\tcase "{f}":\n\t\tt = time.tick_now(); o, _, e := p.decode_{f}(b); u = time.tick_now(); if e != nil {{ os.exit(3) }}\n\t\tw, e = p.encode_{f}(&o); v = time.tick_now(); if e != nil {{ os.exit(4) }}; p.destroy_{f}(&o)\n' for f in FORMATS)
    return "p/p.odin", {"main.odin": f"""package main

import "core:bytes"
import "core:fmt"
import "core:os"
import "core:time"
import "./p"

main :: proc() {{
\tb, _ := os.read_entire_file(os.args[2], context.allocator)
\tw: []u8
\tt, u, v: time.Tick
\tswitch os.args[1] {{
{cases}\tcase:
\t\tos.exit(2)
\t}}
\tfmt.printfln("%d %d %s", i64(time.tick_diff(t, u) / time.Millisecond), i64(time.tick_diff(u, v) / time.Millisecond), bytes.equal(w, b) ? "ok" : "DIFFERENT")
}}
"""}, [[tool("odin"), "build", ".", "-o:speed", "-no-bounds-check", "-out:main"]], ["./main"]


def julia():
    # the first decode and encode compile the code: the second ones are measured
    return "p.jl", {"main.jl": """include("p.jl")
b = read(ARGS[2])
f = getfield(P, Symbol(ARGS[1]))
P.encode(P.decode(f, b)[1])
t = time_ns(); o = P.decode(f, b)[1]; u = time_ns(); w = P.encode(o); v = time_ns()
println((u - t) ÷ 1000000, " ", (v - u) ÷ 1000000, " ", w == b ? "ok" : "DIFFERENT")
"""}, [], [tool("julia"), "--startup-file=no", "main.jl"]


def ocaml():
    cases = "".join(f'  | "{f}" -> run (fun s -> P.{f}.decode_exn s) P.{f}.encode_exn\n' for f in FORMATS)
    return "p.ml", {"main.ml": f"""let () =
  let b = In_channel.with_open_bin Sys.argv.(2) In_channel.input_all in
  let run (type a) (decode : string -> a * int) (encode : a -> string) =
    let t = Sys.time () in
    let o, _ = decode b in
    let u = Sys.time () in
    let w = encode o in
    let v = Sys.time () in
    Printf.printf "%d %d %s\\n" (int_of_float ((u -. t) *. 1000.)) (int_of_float ((v -. u) *. 1000.)) (if w = b then "ok" else "DIFFERENT")
  in
  match Sys.argv.(1) with
{cases}  | _ -> exit 2
"""}, [["ocamlfind", "ocamlopt", "p.ml", "main.ml", "-o", "main"]], ["./main"]


def hike():
    # Hike has no argv: the name of the format and the input are files
    cases = "".join(f'\tif name == "{f}" {{\n\t\tvar o {f}\n\t\tif o.Decode(&dec) != 0 {{\n\t\t\treturn 1\n\t\t}}\n\t\tu = clock()\n\t\tif o.Encode(&enc) != 0 {{\n\t\t\treturn 2\n\t\t}}\n\t}}\n' for f in FORMATS)
    return "p.hike", {"main.hike": f"""package main

func fopen(filename string, mode string) *byte
func fclose(stream *byte) int
func fread(ptr *byte, size int, nmemb int, stream *byte) int
func fseek(stream *byte, offset int, whence int) int
func ftell(stream *byte) int
func clock() int
func printf(format string, ...) int

func readAll(path string) []byte {{
\tfp := fopen(path, "rb")
\tfseek(fp, 0, 2)
\tsize := ftell(fp)
\tfseek(fp, 0, 0)
\tbuf := make([]byte, size)
\tfread(&buf[0], 1, size, fp)
\tfclose(fp)
\treturn buf
}}

func main() int {{
\tname := string(readAll("format.txt"))
\tb := readAll("input.bin")
\tvar dec ebmDecoder = ebmNewDecoder(b)
\tvar enc ebmEncoder = ebmNewEncoder()
\tt := clock()
\tu := t
{cases}\tv := clock()
\tw := ebmEncoderBytes(&enc)
\tsame := len(w) == len(b)
\tfor i := 0; same && i < len(b); i++ {{
\t\tsame = w[i] == b[i]
\t}}
\tif same {{
\t\tprintf("%lld %lld ok\\n", (u - t) / 1000, (v - u) / 1000)
\t}} else {{
\t\tprintf("%lld %lld DIFFERENT\\n", (u - t) / 1000, (v - u) / 1000)
\t}}
\treturn 0
}}
"""}, [[tool("hikec"), "build", "-o", "main", "p.hike", "main.hike"]], ["sh", "-c", 'printf %s "$1" > format.txt; cp "$2" input.bin; exec ./main', "sh"]


LANGUAGES = {f.__name__: f for f in (ts, java, scala, csharp, dart, kotlin, lua, python, ruby, php, swift, go, hike, elixir, ocaml, nim, d, odin, julia)}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(LANGUAGES))
    parser.add_argument("--size", type=int, default=1 << 20)
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--ratio", type=float, default=240)
    parser.add_argument("--tool-dir", type=lambda p: pl.Path(p).resolve(), default=WORK_DIR / "tool")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(args.tool_dir), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="large_array_"))
    failed = []
    try:
        sp.run([args.tool_dir / "ebmgen", "-i", HERE / "probe.bgn", "-o", work / "p.ebm"], check=True, capture_output=True)
        sizes = [args.size // 64, args.size]
        for f in FORMATS:
            for size in sizes:
                (work / f"{f}.{size}").write_bytes(data(f, size))
        for name in args.languages.split(","):
            source, files, build, command = LANGUAGES[name]()
            dir = work / name
            dir.mkdir()
            flags = {"go": ["--package=main"], "elixir": ["--module-name", "Probe"], "julia": ["--module-name", "P"]}.get(name, [])
            (dir / source).parent.mkdir(exist_ok=True)
            (dir / source).write_bytes(sp.run([args.tool_dir / f"ebm2{name}", *flags, "-i", work / "p.ebm"], check=True, capture_output=True).stdout)
            for file, text in files.items():
                (dir / file).write_text(text)
            for step in build:
                r = sp.run(step, cwd=dir, capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"{name}: {' '.join(step)} failed\n{(r.stdout + r.stderr)[-3000:]}")
                    failed.append(name)
                    break
            else:
                for f in FORMATS:
                    times = []
                    for size in sizes:
                        try:
                            r = sp.run([*command, f, work / f"{f}.{size}"], cwd=dir, capture_output=True, text=True, timeout=args.timeout)
                            times.append(r.stdout.split() if r.returncode == 0 and r.stdout else ["", "", "FAIL " + r.stderr[-200:].strip().replace("\n", " ")])
                        except sp.TimeoutExpired:
                            times.append(["", "", f"more than {args.timeout:g} s"])
                    (d0, e0, r0), (d1, e1, r1) = times
                    slow = r0 == r1 == "ok" and any(int(b) > 500 and int(b) > args.ratio * max(int(a), 1) for a, b in ((d0, d1), (e0, e1)))
                    good = r0 == r1 == "ok" and not slow
                    if not good:
                        failed.append(f"{name} {f}")
                    print(f"{name:7} {f:8} decode {d0:>6} -> {d1:>6} ms   encode {e0:>6} -> {e1:>6} ms   {'PASS' if good else 'FAIL ' + ('not linear' if slow else next(r for r in (r0, r1) if r != 'ok'))}", flush=True)
            shutil.rmtree(dir, ignore_errors=True) if not args.keep else None
    finally:
        print(f"work directory: {work}") if args.keep else shutil.rmtree(work)
    print("failed: " + ", ".join(failed) if failed else "all passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
