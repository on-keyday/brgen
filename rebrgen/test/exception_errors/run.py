#!/usr/bin/env python3
"""Checks the kind, the offset, the missing bytes and the text of the errors of the languages that throw
exceptions (ADR 0074): Java, Kotlin, Scala, C#, Python and Ruby. They say the same for the same input.

The formats are those of elixir_errors, and some with fields that are read from the bytes of another
field.

Usage (from rebrgen/, after the tools are built into tool/; the compilers are in PATH):

    python test/exception_errors/run.py [-l java,kotlin,scala,csharp,python,ruby] [--keep]
"""

import argparse
import json
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
SOURCES = {"Dns": "../example/dns.bgn", "WebSocket": "../example/websocket.bgn", "Probe": "test/exception_errors/probe.bgn"}

# (format, input in hex, the kind, the offset, the bytes needed, the message without the offset)
DECODE = [
    ("Dns.PureLabel", "0561", "SHORT_INPUT", 1, 4, "PureLabel.data: input ends: 5 bytes needed, 1 left"),
    ("Dns.PureLabel", "46" + "00" * 70, "INVALID", 0, 0, "PureLabel.length: check failed: length <= 63"),
    ("Dns.DNSLabel", "40", "INVALID", 0, 0, "DNSLabel.decode: unexpected label"),
    # the check is after the two bytes of the group: the last read before it is the second
    ("WebSocket.Frame", "0900", "INVALID", 1, 0, "Frame.FIN: check failed: FIN == 1"),
    ("Probe.Fields", "", "SHORT_INPUT", 0, 1, "Fields.a: input ends: 1 byte needed, 0 left"),
    ("Probe.Fields", "0102", "SHORT_INPUT", 1, 1, "Fields.b: input ends: 2 bytes needed, 1 left"),
    ("Probe.Fields", "010203040506", "SHORT_INPUT", 3, 1, "Fields.c: input ends: 4 bytes needed, 3 left"),
    ("Probe.Fields", "01020304050607", "SHORT_INPUT", 7, 1, "Fields.x..y: input ends: 1 byte needed, 0 left"),
    # the range is not there yet; it is there and too short for Pair
    ("Probe.Range", "04000100", "SHORT_INPUT", 1, 1, "Range.p: input ends: the range needs 4 bytes, 3 left"),
    ("Probe.Range", "03000100", "INVALID", 3, 0, "Pair.r: input ends: 2 bytes needed, 1 left"),
    # a field without a name
    ("Probe.Magic", "61", "SHORT_INPUT", 0, 1, "Magic: input ends: 2 bytes needed, 1 left"),
    ("Probe.Magic", "616301", "INVALID", 0, 0, "Magic: Assertion failed"),
    ("Probe.Magic", "616205", "INVALID", 2, 0, "Magic.n: check failed: n <= LIMIT"),
    # the offset is from the start of the input: after a range, in a range in a range, at an offset
    ("Probe.Ranges", "0502090901020000", "SHORT_INPUT", 6, 2, "Ranges.end: input ends: 4 bytes needed, 2 left"),
    ("Probe.Ranges", "050109090102000000000300", "INVALID", 2, 0, "Inner.x: input ends: 2 bytes needed, 1 left"),
    ("Probe.Ranges", "050209090102000000090707", "SHORT_INPUT", 11, 1, "Ranges.far: subrange out of the input: 2 bytes at offset 11, but the input has 12"),
    ("Probe.Ranges", "050209090102000000030707", "OK", -1, 0, ""),
    # the fields after an array up to the end; of a count, the elements are the least that is missing
    ("Probe.Tail", "01", "SHORT_INPUT", 0, 1, "Tail.body: Input is too short for the fields after the array"),
    ("Probe.Tail", "0102", "OK", -1, 0, ""),
    ("Probe.TailCount", "0000000000000003", "SHORT_INPUT", 8, 1, "TailCount.body: Input is too short for the fields after the array"),
    ("Probe.TailCount", "000000000000000301020304", "SHORT_INPUT", 8, 2, "TailCount.body: Input is too short for the fields after the array"),
    ("Probe.TailRun", "0700", "SHORT_INPUT", 0, 1, "TailRun.body: Input is too short for the fields after the array"),
    ("Probe.TailRange", "010707", "INVALID", 1, 0, "Tail.body: Input is too short for the fields after the array"),
    ("Probe.サンタ", "01020504", "INVALID", 3, 0, "サンタ.decode: check failed: 合計() != 9"),
    # a length above the range of long
    ("Probe.Huge", "ffffffffffffffff00", "INVALID", 8, 0, "Huge.data: length out of range: 18446744073709551615"),
    # a field read from the bytes of another: they are at a known place, also two deep and in a list
    ("Probe.Body", "aa05 04 01020304", "OK", -1, 0, ""),
    ("Probe.Body", "aa05 04 010203", "SHORT_INPUT", 2, 1, "Body.body: input ends: 5 bytes needed, 4 left"),
    ("Probe.Body", "aa04 03 010203", "INVALID", 5, 0, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    ("Probe.Body", "aa05 04 01020900", "INVALID", 5, 0, "Leaf.b: check failed: b != 0x900"),
    ("Probe.Bodies", "02 aa050401020304 aa050401020900", "INVALID", 13, 0, "Leaf.b: check failed: b != 0x900"),
    # data up to the end of the input ends with it
    ("Probe.Rest", "aa 0102 03", "SHORT_INPUT", 3, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    ("Probe.RestIn", "04 aa 0102 03", "INVALID", 4, 0, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    # a range at an offset, up to the end of the whole input, inside of another range
    ("Probe.AtRestIn", "01 02 000100", "SHORT_INPUT", 4, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
]
# (format, the fields that are set: an integer, or the length of an array of bytes, the kind, the message)
ENCODE = [
    ("Dns.PureLabel", {"length": 70, "data": [70]}, "VALUE", "PureLabel.length: check failed: length <= 63"),
    ("Dns.PureLabel", {"length": 3, "data": [2]}, "VALUE", "PureLabel.data: 2 elements, but the length is 3"),
    ("Dns.DNSLabel", {"prefix": 5}, "VALUE", "DNSLabel.prefix: does not fit in 2 bits"),
    ("Dns.DNSLabel", {"prefix": 3}, "VALUE", "DNSLabel: the union holds another case than its condition chooses"),
    ("Probe.Range", {"n": 3}, "VALUE", "Range.p: subrange length mismatch: expected 3, got 4"),
]


def java(work: pl.Path, generate, named) -> list:
    for name in SOURCES:
        generate("ebm2java", name, work / f"{name}.java", "--class-name", name)
    calls = [f'show(() -> new {named(format)}().decode(new {format.split(".")[0]}.BgnInput(hex("{data}"))));' for format, data in DECODE_INPUTS]
    for format, values, *_ in ENCODE:
        sets = " ".join(f"x.{field} = {value};" if isinstance(value, int) else f"x.{field} = new byte[{value[0]}];" for field, value in values.items())
        calls.append(f'show(() -> {{ var x = new {named(format)}(); {sets} x.encode(new {format.split(".")[0]}.BgnOutput()); }});')
    catches = "".join(f" catch ({name}.BgnError e) {{ r = e.kind() + \" \" + e.offset() + \" \" + e.needed() + \" \" + e.getMessage(); same(e.getMessage(), e.path()); }}" for name in SOURCES)
    (work / "Main.java").write_text(f"""public class Main {{
    static byte[] hex(String s) {{ return java.util.HexFormat.of().parseHex(s); }}
    static void same(String message, String path) {{ if (!message.startsWith(path + ": ")) {{ throw new AssertionError(path + " is not the start of " + message); }} }}
    static void show(Runnable f) {{
        String r = "OK -1 0 ";
        try {{ f.run(); }}{catches}
        System.out.println("CASE " + r);
    }}
    public static void main(String[] args) {{
        {(chr(10) + "        ").join(calls)}
    }}
}}
""", encoding="utf-8")
    sp.run(["javac", "-encoding", "UTF-8", *[f"{name}.java" for name in SOURCES], "Main.java"], check=True, cwd=work)
    return ["java", "-Dstdout.encoding=UTF-8", "Main"]


def kotlin(work: pl.Path, generate, named) -> list:
    for name in SOURCES:
        generate("ebm2kotlin", name, work / f"{name}.kt", "--package", name.lower())
    place = lambda format: format.split(".")[0].lower() + "." + named(format).split(".")[1]
    calls = [f'show {{ {place(format)}.decode(hex("{data}")) }}' for format, data in DECODE_INPUTS]
    for format, values, *_ in ENCODE:
        sets = " ".join(f"x.{field} = {value}.toUByte();" if isinstance(value, int) else f"x.{field} = ByteArray({value[0]});" for field, value in values.items())
        calls.append(f"show {{ val x = {place(format)}(); {sets} x.encode() }}")
    # the offset is from the first byte of the array, not from where the decode starts
    calls.append('show { dns.PureLabel.decode(hex("ffff0561"), 2) }')
    catches = "".join(f" catch (e: {name.lower()}.BgnException) {{ same(e.message, e.path); e.kind.toString() + \" \" + e.offset + \" \" + e.needed + \" \" + e.message }}" for name in SOURCES)
    (work / "Main.kt").write_text(f"""fun hex(s: String): ByteArray = java.util.HexFormat.of().parseHex(s)
fun same(message: String, path: String) {{ if (!message.startsWith(path + ": ")) {{ throw AssertionError(path + " is not the start of " + message) }} }}
fun show(f: () -> Unit) {{
    val r = try {{ f(); "OK -1 0 " }}{catches}
    println("CASE " + r)
}}
fun main() {{
    {(chr(10) + "    ").join(calls)}
}}
""", encoding="utf-8")
    sp.run(["kotlinc", "-nowarn", "-include-runtime", "-d", "main.jar", *[f"{name}.kt" for name in SOURCES], "Main.kt"], check=True, cwd=work, env={**os.environ, "LC_ALL": "C.UTF-8"})
    return ["java", "-Dstdout.encoding=UTF-8", "-cp", "main.jar", "MainKt"]


def scala(work: pl.Path, generate, named) -> list:
    for name in SOURCES:
        generate("ebm2scala", name, work / f"{name}.scala", "--object-name", name)
    calls = [f'show {{ new {named(format)}().decode(hex("{data}")) }}' for format, data in DECODE_INPUTS]
    for format, values, *_ in ENCODE:
        sets = " ".join(f"x.{field} = {value};" if isinstance(value, int) else f"x.{field} = new Array[Byte]({value[0]});" for field, value in values.items())
        calls.append(f"show {{ val x = new {named(format)}(); {sets} x.encode() }}")
    catches = "".join(f"\n      case e: {name}.BgnError => same(e.getMessage, e.path); s\"${{e.kind}} ${{e.offset}} ${{e.needed}} ${{e.getMessage}}\"" for name in SOURCES)
    (work / "Main.scala").write_text(f"""object Main {{
  def hex(s: String): Array[Byte] = java.util.HexFormat.of().parseHex(s)
  def same(message: String, path: String): Unit = if (!message.startsWith(path + ": ")) throw new AssertionError(path + " is not the start of " + message)
  def show(f: => Unit): Unit = {{
    val r = try {{ f; "OK -1 0 " }} catch {{{catches}
    }}
    println("CASE " + r)
  }}
  def main(args: Array[String]): Unit = {{
    {(chr(10) + "    ").join(calls)}
  }}
}}
""", encoding="utf-8")
    command = [os.environ.get("SCALA_CLI", "scala-cli"), "--power", "run", "--server=false", ".", "--main-class", "Main", "--command", "--"]
    made = sp.run(command, check=True, cwd=work, stdout=sp.PIPE, text=True, encoding="utf-8", env={**os.environ, "LC_ALL": "C.UTF-8"})
    java, *rest = made.stdout.splitlines()
    return [java, "-Dstdout.encoding=UTF-8", *rest]


def csharp(work: pl.Path, generate, named) -> list:
    for name in SOURCES:
        generate("ebm2csharp", name, work / f"{name}.cs", "--class-name", name)
    calls = [f'Show(() => new {named(format)}().decode(new {format.split(".")[0]}.BgnInput(System.Convert.FromHexString("{data}"))));' for format, data in DECODE_INPUTS]
    for format, values, *_ in ENCODE:
        sets = " ".join(f"x.{field} = {value};" if isinstance(value, int) else f"x.{field} = new byte[{value[0]}];" for field, value in values.items())
        calls.append(f'Show(() => {{ var x = new {named(format)}(); {sets} x.encode(new {format.split(".")[0]}.BgnOutput()); }});')
    catches = "".join(f" catch ({name}.BgnError e) {{ r = e.Kind + \" \" + e.Offset + \" \" + e.Needed + \" \" + e.Message; Same(e.Message, e.Path); }}" for name in SOURCES)
    (work / "Program.cs").write_text(f"""public static class Program {{
    static void Same(string message, string path) {{ if (!message.StartsWith(path + ": ", System.StringComparison.Ordinal)) {{ throw new System.Exception(path + " is not the start of " + message); }} }}
    static void Show(System.Action f) {{
        string r = "OK -1 0 ";
        try {{ f(); }}{catches}
        System.Console.WriteLine("CASE " + r);
    }}
    public static void Main() {{
        System.Console.OutputEncoding = new System.Text.UTF8Encoding(false);
        {(chr(10) + "        ").join(calls)}
    }}
}}
""", encoding="utf-8")
    (work / "errors.csproj").write_text("""<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>net8.0</TargetFramework>
    <RollForward>LatestMajor</RollForward>
    <Nullable>disable</Nullable>
    <InvariantGlobalization>true</InvariantGlobalization>
  </PropertyGroup>
</Project>
""")
    env = {**os.environ, "DOTNET_CLI_TELEMETRY_OPTOUT": "1", "DOTNET_NOLOGO": "1", "DOTNET_CLI_UI_LANGUAGE": "en"}
    sp.run(["dotnet", "build", "-nologo", "-v", "quiet", "-clp:ErrorsOnly;NoSummary"], check=True, cwd=work, env=env)
    return ["dotnet", "bin/Debug/net8.0/errors.dll"]


def python(work: pl.Path, generate, named) -> list:
    for name in SOURCES:
        generate("ebm2python", name, work / f"{name}.py")
    (work / "main.py").write_text("""import io, json, pickle, sys
import """ + ", ".join(SOURCES) + """
def show(f):
    r = "OK -1 0 "
    try:
        f()
    except Exception as e:
        assert isinstance(e, sys.modules[type(e).__module__].BgnError), repr(e)
        assert isinstance(e, EOFError) == (e.kind == "SHORT_INPUT") and str(e).startswith(e.path + ": "), repr(e)
        again = pickle.loads(pickle.dumps(e))
        assert (str(again), vars(again)) == (str(e), vars(e))
        r = f"{e.kind} {-1 if e.offset is None else e.offset} {e.needed} {e}"
    print("CASE " + r)
def encode(x, values):
    for field, value in values.items():
        setattr(x, field, value if isinstance(value, int) else bytes(value[0]))
    x.encode(io.BytesIO())
class Pipe(io.RawIOBase):
    def __init__(self, data):
        self.data = io.BytesIO(data)
    def readable(self):
        return True
    def readinto(self, b):
        return self.data.readinto(b)
decodes, encodes = json.load(open("cases.json", encoding="utf-8"))
find = lambda name: getattr(sys.modules[name.split(".")[0]], name.split(".")[1])
for name, data in decodes:
    show(lambda: find(name)().decode(io.BytesIO(bytes.fromhex(data))))
for name, values in encodes:
    show(lambda: encode(find(name)(), values))
# the offset is the position in the stream, not from where the decode starts
def later():
    stream = io.BytesIO(bytes.fromhex("ffff0561"))
    stream.read(2)
    Dns.PureLabel().decode(stream)
show(later)
# a stream that cannot seek has no position
show(lambda: Dns.PureLabel().decode(io.BufferedReader(Pipe(bytes.fromhex("0561")))))
show(lambda: Probe.Ranges().decode(io.BufferedReader(Pipe(bytes.fromhex("050109090102000000000300")))))
""", encoding="utf-8")
    (work / "cases.json").write_text(json.dumps([[(named(format), data) for format, data in DECODE_INPUTS], [(named(format), values) for format, values, *_ in ENCODE]]), encoding="utf-8")
    return [sys.executable, "-X", "utf8", "main.py"]


def ruby(work: pl.Path, generate, named) -> list:
    for name in SOURCES:
        generate("ebm2ruby", name, work / f"{name}.rb")
    (work / "main.rb").write_text("""require "json"
require "stringio"
""" + "".join(f'require_relative "{name}"\n' for name in SOURCES) + """
def show
  r = "OK -1 0 "
  begin
    yield
  rescue BgnError => e
    short = e.kind == "SHORT_INPUT"
    raise "another class: #{e.class}" unless e.is_a?(short ? EOFError : RuntimeError) && e.is_a?(EOFError) == short && e.message.start_with?(e.path + ": ")
    r = "#{e.kind} #{e.offset || -1} #{e.needed} #{e.message}"
  end
  puts "CASE " + r
end
def encode(x, values)
  values.each { |field, value| x.public_send(field + "=", value.is_a?(Integer) ? value : [0] * value[0]) }
  x.encode(StringIO.new)
end
# the name is the one of the code (Range is one of Ruby, and is Range_ebm there)
def find(name)
  Object.const_get(name.split(".")[1])
end
def pipe(hex)
  reader, writer = IO.pipe(binmode: true)
  writer.write([hex].pack("H*"))
  writer.close
  reader
end
decodes, encodes = JSON.parse(File.read("cases.json", encoding: "utf-8"))
decodes.each { |name, data| show { find(name).new.decode(StringIO.new([data].pack("H*"))) } }
encodes.each { |name, values| show { encode(find(name).new, values) } }
# the offset is the position in the stream, not from where the decode starts
show do
  stream = StringIO.new(["ffff0561"].pack("H*"))
  stream.read(2)
  PureLabel.new.decode(stream)
end
# a stream that cannot seek has no position
show { PureLabel.new.decode(pipe("0561")) }
show { Ranges.new.decode(pipe("050109090102000000000300")) }
""", encoding="utf-8")
    (work / "cases.json").write_text(json.dumps([[(named(format), data) for format, data in DECODE_INPUTS], [(named(format), values) for format, values, *_ in ENCODE]]), encoding="utf-8")
    return ["ruby", "-Ku", "-Eutf-8", "main.rb"]


LANGUAGES = {"java": java, "kotlin": kotlin, "scala": scala, "csharp": csharp, "python": python, "ruby": ruby}
DECODE_INPUTS = [(format, data.replace(" ", "")) for format, data, *_ in DECODE]
# what a language says besides the cases above
STREAM = [
    ("Dns.PureLabel at 2", "SHORT_INPUT 3 4 PureLabel.data: input ends: 5 bytes needed, 1 left (at offset 3)"),
    ("Dns.PureLabel of a pipe", "SHORT_INPUT -1 4 PureLabel.data: input ends: 5 bytes needed, 1 left"),
    ("Probe.Ranges of a pipe", "INVALID -1 0 Inner.x: input ends: 2 bytes needed, 1 left"),
]
MORE = {"kotlin": STREAM[:1], "python": STREAM, "ruby": STREAM}
# Python and Ruby read from the stream that they were given, which does not say where the last read started: the
# offset of a check is where the stream is then. The bytes of the last read before each check
LAST_READ = {
    "PureLabel.length: check failed: length <= 63": 1,
    "DNSLabel.decode: unexpected label": 1,
    "Frame.FIN: check failed: FIN == 1": 1,
    "Magic: Assertion failed": 2,
    "Magic.n: check failed: n <= LIMIT": 1,
    "サンタ.decode: check failed: 合計() != 9": 1,
    "Leaf.b: check failed: b != 0x900": 2,
}


def run(language: str, ebms: pl.Path, work: pl.Path) -> int:
    # the name in the code of each format (a letter that is not ASCII is u<hex>, ADR 0044; a name of the
    # language gets a mark): the generator lists them in its test info
    names = {}

    def generate(tool: str, name: str, output: pl.Path, *flags: str) -> None:
        info = output.with_name(output.name + ".info.json")
        output.write_bytes(sp.run([WORK_DIR / "tool" / tool, "-i", ebms / f"{name}.ebm", "--test-info", info, *flags], check=True, capture_output=True).stdout)
        names[name] = json.loads(info.read_text(encoding="utf-8")).get("type_names", {})

    def named(format: str) -> str:
        module, name = format.split(".")
        return f"{module}.{names.get(module, {}).get(name, name)}"

    decode = DECODE
    if language in ("python", "ruby"):
        decode = [(format, data, kind, offset + LAST_READ.get(message, 0), needed, message) for format, data, kind, offset, needed, message in DECODE]
    cases = [(f"{format} {data}", f"{kind} {offset} {needed} " + (message + (f" (at offset {offset})" if offset >= 0 else "") if message else ""))
             for format, data, kind, offset, needed, message in decode]
    cases += [(f"{format} {json.dumps(values)}", f"{kind} -1 0 {message}") for format, values, kind, message in ENCODE]
    cases += MORE.get(language, [])
    work.mkdir()
    r = sp.run(LANGUAGES[language](work, generate, named), cwd=work, capture_output=True, text=True, encoding="utf-8")
    got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
    fails = 0
    for i, (case, want) in enumerate(cases):
        line = got[i] if i < len(got) else "(nothing)"
        if line != want:
            fails += 1
            print(f"FAIL {language}: {case}: {line}   want: {want}")
    if fails:
        print(r.stderr[-2000:])
    print(f"{language}: {len(cases) - fails}/{len(cases)}", flush=True)
    return fails


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(LANGUAGES))
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="exception_errors_"))
    try:
        for name, source in SOURCES.items():
            sp.run([WORK_DIR / "tool" / "ebmgen", "-i", WORK_DIR / source, "-o", work / f"{name}.ebm"], check=True, capture_output=True)
        fails = sum([run(language, work, work / language) for language in args.languages.split(",")])
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
