#!/usr/bin/env python3
"""A new object starts with the value of its fields `name :T(constant)` (ADR 0088).

This generates fixed.bgn for each language, makes a new object, encodes it without setting a field,
and compares the bytes. The encode checks each of these fields, so it fails if one does not start
with its constant. The languages that are not here (Go, C, TypeScript, Rust, ...) have no place for
the first value of a field: an object of theirs starts with zeros.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/initial_values/run.py [-l python,java,...] [-j N]
"""
import argparse
import concurrent.futures as cf
import os
import pathlib as pl
import shutil
import struct
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
sys.path.insert(0, str(HERE.parent / "encode_range"))
import run as encode_range  # noqa: E402  (the project file of C#, the include path of futils)

EXPECTED = (struct.pack(">IIBHQq", 0x89504E47, 0x89504E48, 7, 7, (1 << 64) - 1, -(1 << 63)) + b"\xff\xff\xfe\x80\xff"
            + struct.pack("<H", 0xFFFE) + bytes([0x80 | 100]) + struct.pack(">fB", 2.0, 5) + b"\x01\x02\x03\x04\x00" + b"\x00\x01")


def tool(name: str) -> str:
    return shutil.which(name) or os.environ.get(name.upper().replace("-", "_")) or name


# language: (the file of the generated code, the flags of the generator, the file of the program, its text, the commands).
# The program prints the bytes in hex.
PROGRAMS = {
    "python": ("probe.py", [], "main.py", "import io, probe\nb = io.BytesIO()\nprobe.Fixed().encode(b)\nprint(b.getvalue().hex())\n", [[sys.executable, "main.py"]]),
    "ruby": ("probe.rb", [], "main.rb", "require_relative 'probe'\nrequire 'stringio'\nio = StringIO.new(String.new(encoding: Encoding::BINARY))\nFixed.new.encode(io)\nputs io.string.unpack1('H*')\n", [["ruby", "main.rb"]]),
    "lua": ("probe.lua", [], "main.lua", "local m = dofile('probe.lua')\nprint((m.Fixed.new():encode():gsub('.', function(c) return ('%02x'):format(c:byte()) end)))\n", [[shutil.which("lua5.4") or tool("lua"), "main.lua"]]),
    "php": ("probe.php", [], "main.php", "<?php\nrequire __DIR__ . '/probe.php';\necho bin2hex((new \\Brgen\\Fixed())->encode()), \"\\n\";\n", [[tool("php"), "main.php"]]),
    "java": ("BgnGenerated.java", [], "Main.java", """public class Main {
    public static void main(String[] args) {
        var out = new java.io.ByteArrayOutputStream();
        new BgnGenerated.Fixed().encode(out);
        System.out.println(java.util.HexFormat.of().formatHex(out.toByteArray()));
    }
}
""", [["javac", "BgnGenerated.java", "Main.java"], ["java", "-cp", ".", "Main"]]),
    "kotlin": ("probe.kt", [], "main.kt", 'fun main() { println(Fixed().encode().joinToString("") { "%02x".format(it) }) }\n',
               [[tool("kotlinc"), "-nowarn", "-include-runtime", "-d", "main.jar", "main.kt", "probe.kt"], ["java", "-jar", "main.jar"]]),
    "scala": ("probe.scala", [], "Main.scala", """object Main {
  def main(args: Array[String]): Unit = println(new BgnGenerated.Fixed().encode().map(b => f"${b & 0xff}%02x").mkString)
}
""", [[tool("scala-cli"), "--power", "run", "--server=false", ".", "--main-class", "Main"]]),
    "csharp": ("BgnGenerated.cs", [], "Program.cs", """public class Program {
    public static int Main(string[] args) {
        var s = new System.IO.MemoryStream();
        new BgnGenerated.Fixed().encode(s);
        System.Console.WriteLine(System.Convert.ToHexString(s.ToArray()).ToLower());
        return 0;
    }
}
""", [["dotnet", "build", "-nologo", "-v", "quiet", "-o", "out"], ["dotnet", "out/probe.dll"]]),
    "cpp": ("probe.hpp", [], "main.cpp", """#include <cstdio>
#include <cstdint>
#include "probe.hpp"
int main() {
    Fixed o;
    std::uint8_t buf[128];
    ::futils::binary::writer w{::futils::view::wvec(buf, sizeof buf)};
    if (auto err = o.encode(w)) return 1;
    for (auto b : w.written()) std::printf("%02x", b);
    std::printf("\\n");
}
""", [["clang++", "-std=c++20", "-w", "-I", encode_range.futils_include(), "main.cpp", "-o", "main"], ["./main"]]),
    "swift": ("probe.swift", [], "main.swift", """let digits = Array("0123456789abcdef")
print(String(try Fixed().encode().flatMap { [digits[Int($0 >> 4)], digits[Int($0 & 15)]] }))
""", [[tool("swiftc"), "-module-cache-path", "module_cache", "-o", "main", "main.swift", "probe.swift"], ["./main"]]),
    "zig": ("probe.zig", [], "main.zig", """const std = @import("std");
const probe = @import("probe.zig");
pub fn main() !void {
    var buf: [128]u8 = undefined;
    var out = std.io.fixedBufferStream(&buf);
    var o: probe.Fixed = .{};
    try o.encode(out.writer());
    for (out.getWritten()) |b| std.debug.print("{x:0>2}", .{b});
    std.debug.print("\\n", .{});
}
""", [["zig", "build-exe", "main.zig", "-femit-bin=main", "--cache-dir", "cache", "--global-cache-dir", "cache"], ["./main"]]),
    "dart": ("probe.dart", [], "main.dart", "import 'probe.dart';\nvoid main() => print(Fixed().encode().map((b) => b.toRadixString(16).padLeft(2, '0')).join());\n",
             [[tool("dart"), "--suppress-analytics", "compile", "exe", "-o", "main.exe", "main.dart"], ["./main.exe"]]),
    "elixir": ("probe.ex", ["--module-name", "Probe"], "main.exs", "{:ok, b} = Probe.Fixed.encode(Probe.Fixed.new())\nIO.puts(Base.encode16(IO.iodata_to_binary(b), case: :lower))\n",
               [["elixirc", "-o", ".", "probe.ex"], ["elixir", "-pa", ".", "main.exs"]]),
    "ocaml": ("probe.ml", [], "main.ml", """let () = match Probe.Fixed.encode (Probe.Fixed.create ()) with
  | Error e -> prerr_endline (Probe.Bgn.to_string e); exit 1
  | Ok s -> String.iter (fun c -> Printf.printf "%02x" (Char.code c)) s; print_newline ()
""", [["ocamlfind", "ocamlopt", "probe.ml", "main.ml", "-o", "main"], ["./main"]]),
    "nim": ("probe.nim", [], "main.nim", """import std/strutils
import probe
var line = ""
for b in Fixed().encode(): line.add toLowerAscii(toHex(b))
echo line
""", [[tool("nim"), "c", "--hints:off", "--warnings:off", "--nimcache:cache", "-o:main", "main.nim"], ["./main"]]),
    "d": ("probe.d", ["--module-name=probe"], "main.d", "import std.stdio, probe;\nvoid main() { Fixed o; foreach (b; o.encode()) writef(\"%02x\", b); writeln(); }\n", [[tool("ldc2"), "-of=main", "main.d", "probe.d"], ["./main"]]),
    "julia": ("probe.jl", [], "main.jl", "", [[tool("julia"), "--startup-file=no", "main.jl"]]),
    "ada": ("probe.ada", ["--package-name=Probe"], "main.adb", """with Ada.Text_IO;
with Bgn;
with Probe;
procedure Main is
   use type Bgn.U8, Bgn.U64;
   Output : Bgn.Byte_Vector;
   St     : Bgn.Status;
   O      : Probe.Fixed;
   Digit  : constant String := "0123456789abcdef";
begin
   Probe.Encode (O, Output, St);
   if not St.Ok then
      Ada.Text_IO.Put_Line (Bgn.Image (St));
   end if;
   for I in 1 .. Bgn.Byte_Vectors.Length (Output) loop
      declare
         B : constant Integer := Integer (Bgn.Byte_Vectors.Element (Output, I - 1));
      begin
         Ada.Text_IO.Put (Digit (B / 16 + 1) & Digit (B mod 16 + 1));
      end;
   end loop;
   Ada.Text_IO.New_Line;
end Main;
""", [["gnatchop", "-gnat2022", "-q", "-w", "probe.ada"], ["gnatmake", "-q", "-gnat2022", "-gnatws", "-o", "main", "main.adb"], ["./main"]]),
    "systemverilog": ("probe.sv", ["--package-name=probe"], "main.sv", """module main;
    initial begin
        automatic probe::Fixed o = new;
        automatic probe::BgnWriter w = new;
        automatic probe::BgnError e = o.encode(w);
        automatic string line = "";
        if (e != null) $display("%s", e.msg);
        foreach (w.data[i]) line = {line, $sformatf("%02x", w.data[i])};
        $display("%s", line);
        $finish(0);
    end
endmodule
""", [[tool("verilator"), "--binary", "-j", "2", "-Wno-WIDTH", "-Wno-UNSIGNED", "-Wno-CMPCONST", "-Wno-SHORTREAL", "--top-module", "main",
       "--Mdir", "obj", "-o", "main", "probe.sv", "main.sv"], ["./obj/main", "+verilator+quiet"]]),
}


def check(lang: str, ebm: pl.Path, work: pl.Path) -> str:
    """Empty if the language is right, else what is wrong"""
    source, flags, main, text, commands = PROGRAMS[lang]
    dir = work / lang
    dir.mkdir()
    made = sp.run([WORK_DIR / "tool" / f"ebm2{lang}", "-i", ebm, *flags], capture_output=True)
    if made.returncode != 0:
        return f"the generator failed: {made.stderr.decode()[-500:]}"
    (dir / source).write_bytes(made.stdout)
    if lang == "julia":
        module = next(line.split()[1] for line in made.stdout.decode().splitlines() if line.startswith("module "))
        text = f'include("probe.jl")\nprintln(bytes2hex({module}.encode({module}.Fixed())))\n'
    if lang == "csharp":
        (dir / "probe.csproj").write_text(encode_range.CSPROJ)
    (dir / main).write_text(text)
    for command in commands:
        ran = sp.run(command, cwd=dir, capture_output=True, text=True)
        if ran.returncode != 0:
            return f"{' '.join(map(str, command))}: exit {ran.returncode}\n{(ran.stdout + ran.stderr)[:1500]}"
    got = (ran.stdout + ran.stderr if lang == "zig" else ran.stdout).strip()
    if lang == "systemverilog":
        got = got.splitlines()[0] if got else got  # Verilator writes a line of $finish after it
    return "" if got == EXPECTED.hex() else f"got  {got}\nwant {EXPECTED.hex()}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(PROGRAMS))
    parser.add_argument("-j", "--jobs", type=int, default=1)
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    languages = args.languages.split(",")
    failed = 0
    with tempfile.TemporaryDirectory(prefix="initial_values_") as tmp:
        work = pl.Path(tmp)
        ebm = work / "fixed.ebm"
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", HERE / "fixed.bgn", "-o", ebm], check=True)
        with cf.ThreadPoolExecutor(args.jobs) as pool:
            for lang, wrong in zip(languages, pool.map(lambda l: check(l, ebm, work), languages)):
                print(f"{lang}: {wrong or 'ok'}", flush=True)
                failed += bool(wrong)
    print(f"{len(languages) - failed}/{len(languages)}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
