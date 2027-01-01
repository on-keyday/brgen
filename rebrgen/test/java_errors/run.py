#!/usr/bin/env python3
"""Checks the kind, the offset, the missing bytes and the text of the errors of ebm2java (ADR 0074).

The formats are those of elixir_errors, and some with fields that are read from the bytes of another
field.

Usage (from rebrgen/, after the tools are built into tool/; javac and java are in PATH):

    python test/java_errors/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
SOURCES = {"Dns": "../example/dns.bgn", "WebSocket": "../example/websocket.bgn", "Probe": "test/java_errors/probe.bgn"}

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
    ("Probe.List", "02 aa050401020304 aa050401020900", "INVALID", 13, 0, "Leaf.b: check failed: b != 0x900"),
    # data up to the end of the input ends with it
    ("Probe.Rest", "aa 0102 03", "SHORT_INPUT", 3, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    ("Probe.RestIn", "04 aa 0102 03", "INVALID", 4, 0, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    # a range at an offset, up to the end of the whole input, inside of another range
    ("Probe.AtRestIn", "01 02 000100", "SHORT_INPUT", 4, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
]
# (format, the statements that set the value x, the kind, the message)
ENCODE = [
    ("Dns.PureLabel", "x.length = 70; x.data = new byte[70];", "VALUE", "PureLabel.length: check failed: length <= 63"),
    ("Dns.PureLabel", "x.length = 3; x.data = new byte[2];", "VALUE", "PureLabel.data: 2 elements, but the length is 3"),
    ("Dns.DNSLabel", "x.prefix = 5;", "VALUE", "DNSLabel.prefix: does not fit in 2 bits"),
    ("Dns.DNSLabel", "x.prefix = 3;", "VALUE", "DNSLabel: the union holds another case than its condition chooses"),
    ("Probe.Range", "x.n = 3;", "VALUE", "Range.p: subrange length mismatch: expected 3, got 4"),
]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="java_errors_"))
    fails = 0
    cases = [(f"{format} {data}", f"{kind} {offset} {needed} " + (message + (f" (at offset {offset})" if offset >= 0 else "") if message else ""))
             for format, data, kind, offset, needed, message in DECODE]
    cases += [(f"{format} {values}", f"{kind} -1 0 {message}") for format, values, kind, message in ENCODE]
    calls = [f'show(() -> new {format}().decode(new {format.split(".")[0]}.BgnInput(hex("{data.replace(" ", "")}"))));' for format, data, *_ in DECODE]
    calls += [f'show(() -> {{ var x = new {format}(); {values} x.encode(new {format.split(".")[0]}.BgnOutput()); }});' for format, values, *_ in ENCODE]
    catches = "".join(f" catch ({name}.BgnError e) {{ r = e.kind() + \" \" + e.offset() + \" \" + e.needed() + \" \" + e.getMessage(); same(e.getMessage(), e.path()); }}" for name in SOURCES)
    try:
        for name, source in SOURCES.items():
            sp.run([WORK_DIR / "tool" / "ebmgen", "-i", WORK_DIR / source, "-o", work / "a.ebm"], check=True, capture_output=True)
            (work / f"{name}.java").write_bytes(sp.run([WORK_DIR / "tool" / "ebm2java", "-i", work / "a.ebm", "--class-name", name], check=True, capture_output=True).stdout)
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
        r = sp.run(["java", "-Dstdout.encoding=UTF-8", "Main"], cwd=work, capture_output=True, text=True, encoding="utf-8")
        got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
        for i, (case, want) in enumerate(cases):
            line = got[i] if i < len(got) else "(nothing)"
            ok = line == want
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{case}: {line}" + ("" if ok else f"   want: {want}"))
        if fails:
            print(r.stderr[-2000:])
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print(f"failed: {fails}" if fails else "all passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
