#!/usr/bin/env python3
"""Checks the kind, the offset, the missing bytes and the text of the errors of ebm2dart (ADR 0074).

The formats and the inputs are those of exception_errors (test/exception_errors/probe.bgn). Each .bgn is
its own library; main.dart imports them with a prefix. The second and the third are made with
--runtime-import: they throw the BgnException of the first. It also checks that
BgnException(message) is unspecified and that an error of the user passes as it is.

Usage (from rebrgen/, after the tools are built into tool/; dart is in PATH or in DART):

    python test/dart_errors/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
SOURCES = {"dns": "../example/dns.bgn", "websocket": "../example/websocket.bgn", "probe": "test/exception_errors/probe.bgn"}
# The cases of the others without the format サンタ, as an identifier of Dart is ASCII.
# the library of a format
LIBRARY = {"PureLabel": "dns", "DNSLabel": "dns", "Frame": "websocket"}

# (format, input in hex, the kind, the offset, the bytes needed, the message without the offset)
DECODE = [
    ("PureLabel", "0561", "shortInput", 1, 4, "PureLabel.data: input ends: 5 bytes needed, 1 left"),
    ("PureLabel", "46" + "00" * 70, "invalid", 0, 0, "PureLabel.length: check failed: length <= 63"),
    ("DNSLabel", "40", "invalid", 0, 0, "DNSLabel.decode: unexpected label"),
    # the check is after the two bytes of the group: the last read before it is the second
    ("Frame", "0900", "invalid", 1, 0, "Frame.FIN: check failed: FIN == 1"),
    ("Fields", "", "shortInput", 0, 1, "Fields.a: input ends: 1 byte needed, 0 left"),
    ("Fields", "0102", "shortInput", 1, 1, "Fields.b: input ends: 2 bytes needed, 1 left"),
    ("Fields", "010203040506", "shortInput", 3, 1, "Fields.c: input ends: 4 bytes needed, 3 left"),
    ("Fields", "01020304050607", "shortInput", 7, 1, "Fields.x..y: input ends: 1 byte needed, 0 left"),
    # the range is not there yet; it is there and too short for Pair
    ("Range", "04000100", "shortInput", 1, 1, "Range.p: input ends: the range needs 4 bytes, 3 left"),
    ("Range", "03000100", "invalid", 3, 0, "Pair.r: input ends: 2 bytes needed, 1 left"),
    # a field without a name
    ("Magic", "61", "shortInput", 0, 1, "Magic: input ends: 2 bytes needed, 1 left"),
    ("Magic", "616301", "invalid", 0, 0, "Magic: Assertion failed"),
    ("Magic", "616205", "invalid", 2, 0, "Magic.n: check failed: n <= LIMIT"),
    # the offset is from the start of the input: after a range, in a range in a range, at an offset
    ("Ranges", "0502090901020000", "shortInput", 6, 2, "Ranges.end: input ends: 4 bytes needed, 2 left"),
    ("Ranges", "050109090102000000000300", "invalid", 2, 0, "Inner.x: input ends: 2 bytes needed, 1 left"),
    ("Ranges", "050209090102000000090707", "shortInput", 11, 1, "Ranges.far: subrange out of the input: 2 bytes at offset 11, but the input has 12"),
    ("Ranges", "050209090102000000030707", "OK", -1, 0, ""),
    # the fields after an array up to the end; of a count, the elements are the least that is missing
    ("Tail", "01", "shortInput", 0, 1, "Tail.body: Input is too short for the fields after the array"),
    ("Tail", "0102", "OK", -1, 0, ""),
    ("TailCount", "0000000000000003", "shortInput", 8, 1, "TailCount.body: Input is too short for the fields after the array"),
    ("TailCount", "000000000000000301020304", "shortInput", 8, 2, "TailCount.body: Input is too short for the fields after the array"),
    ("TailRun", "0700", "shortInput", 0, 1, "TailRun.body: Input is too short for the fields after the array"),
    ("TailRange", "010707", "invalid", 1, 0, "Tail.body: Input is too short for the fields after the array"),
    ("サンタ", "01020504", "invalid", 3, 0, "サンタ.decode: check failed: 合計() != 9"),
    # a length above the range of Int
    ("Huge", "ffffffffffffffff00", "invalid", 8, 0, "Huge.data: length out of range: -1"),
    # a field read from the bytes of another: they are at a known place, also two deep and in a list
    ("Body", "aa05 04 01020304", "OK", -1, 0, ""),
    ("Body", "aa05 04 010203", "shortInput", 2, 1, "Body.body: input ends: 5 bytes needed, 4 left"),
    ("Body", "aa04 03 010203", "invalid", 5, 0, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    ("Body", "aa05 04 01020900", "invalid", 5, 0, "Leaf.b: check failed: b != 0x900"),
    ("Bodies", "02 aa050401020304 aa050401020900", "invalid", 13, 0, "Leaf.b: check failed: b != 0x900"),
    # data up to the end of the input ends with it
    ("Rest", "aa 0102 03", "shortInput", 3, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    ("RestIn", "04 aa 0102 03", "invalid", 4, 0, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    # a range at an offset, up to the end of the whole input, inside of another range
    ("AtRestIn", "01 02 000100", "shortInput", 4, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    # decode(data, offset) counts from the start of the data
    ("Fields", "ffff 0102", "shortInput", 3, 1, "Fields.b: input ends: 2 bytes needed, 1 left", 2),
]
# (format, the statements that set the value x, the kind, the message)
ENCODE = [
    ("PureLabel", "x.length = 70; x.data = Uint8List(70);", "value", "PureLabel.length: check failed: length <= 63"),
    ("PureLabel", "x.length = 3; x.data = Uint8List(2);", "value", "PureLabel.data: check failed: data.length == length"),
    ("DNSLabel", "x.prefix = 5;", "value", "DNSLabel.prefix: does not fit in 2 bits"),
    ("DNSLabel", "x.prefix = 3;", "value", "DNSLabel: the union holds another case than its condition chooses"),
    ("Range", "x.n = 3;", "value", "Range.p: subrange length mismatch: expected 3, got 4"),
]

MAIN = """import 'dart:typed_data';
import 'dns.dart' as dns;
import 'websocket.dart' as websocket;
import 'probe.dart' as probe;

Uint8List hex(String s) {
  final r = Uint8List(s.length ~/ 2);
  for (var i = 0; i < r.length; i++) {
    r[i] = int.parse(s.substring(i * 2, i * 2 + 2), radix: 16);
  }
  return r;
}

void show(void Function() f) {
  var r = 'OK -1 0 ';
  try {
    f();
  } catch (e) {
    if (e is dns.BgnException) {
      final d = e;
      r = '${d.kind.name} ${d.offset} ${d.needed} ${d.message}';
      if (d.path.isNotEmpty && !d.message.startsWith('${d.path}: ')) {
        r += ' / the path ${d.path} is not the start';
      }
      if (e.toString() != 'BgnException: ${d.message}') {
        r += ' / toString is ${e}';
      }
    } else {
      r = 'another error: ${e.runtimeType}: $e';
    }
  }
  print('CASE $r');
}

void main() {
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    dart = shutil.which("dart") or os.environ.get("DART")
    if not dart:
        sys.exit("no dart: put it in PATH or in DART")
    work = pl.Path(tempfile.mkdtemp(prefix="dart_errors_"))
    fails = 0
    cases = []
    calls = []
    for format, data, kind, offset, needed, message, *at in DECODE:
        if not format.isascii():
            continue  # an identifier of Dart is ASCII: ebm2dart cannot name サンタ yet
        at = at[0] if at else 0
        lib = LIBRARY.get(format, "probe")
        cases.append((f"{format} {data}", f"{kind} {offset} {needed} " + (message + (f" (at offset {offset})" if offset >= 0 else "") if message else "")))
        calls.append(f'  show(() => {lib}.{format}.decode(hex("{data.replace(" ", "")}"), {at}));')
    for format, values, kind, message in ENCODE:
        lib = LIBRARY.get(format, "probe")
        cases.append((f"{format} {values}", f"{kind} -1 0 {message}"))
        calls.append(f"  show(() {{ final x = {lib}.{format}(); {values} x.encode(); }});")
    cases.append(("BgnException(message)", "unspecified -1 0 mine"))
    calls.append("  show(() => throw dns.BgnException('mine'));")
    cases.append(("a StateError of the user", "another error: StateError: Bad state: mine"))
    calls.append("  show(() => throw StateError('mine'));")
    try:
        for name, source in SOURCES.items():
            source = WORK_DIR / source
            if name == "probe":
                # without the names that are not ASCII: from the comment before them up to the next format
                text = source.read_text(encoding="utf-8")
                start = text.index("# names that are not ASCII")
                end = text.index("format Inner:")
                source = work / "probe.bgn"
                source.write_text(text[:start] + text[end:], encoding="utf-8")
            sp.run([WORK_DIR / "tool" / "ebmgen", "-i", source, "-o", work / "a.ebm"], check=True, capture_output=True)
            out = sp.run([WORK_DIR / "tool" / "ebm2dart", "-i", work / "a.ebm", *(["--runtime-import=dns.dart"] if name != "dns" else [])], check=True, capture_output=True).stdout
            (work / f"{name}.dart").write_bytes(out)
        (work / "main.dart").write_text(MAIN + "\n".join(calls) + "\n}\n", encoding="utf-8")
        # --suppress-analytics: the analytics of the dart command write to $HOME, which may not be writable
        r = sp.run([dart, "--suppress-analytics", "run", "main.dart"], cwd=work, capture_output=True, text=True, encoding="utf-8")
        got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
        for i, (case, want) in enumerate(cases):
            line = got[i] if i < len(got) else "(nothing)"
            ok = line == want
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{case}: {line}" + ("" if ok else f"   want: {want}"))
        if fails:
            print(r.stderr[-3000:])
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print(f"failed: {fails}" if fails else "all passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
