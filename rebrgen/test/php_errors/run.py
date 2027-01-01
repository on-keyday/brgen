#!/usr/bin/env python3
"""Checks the kind, the offset, the missing bytes and the text of the errors of ebm2php (ADR 0074).

The formats and the inputs are those of exception_errors (test/exception_errors/probe.bgn), in one namespace: the
first file that is loaded declares the runtime. It also checks that getCode() is the kind, that an
exception of a fn of the user passes as it is, and that new BgnError($message) is UNSPECIFIED.

Usage (from rebrgen/, after the tools are built into tool/; php is in PATH or in PHP):

    python test/php_errors/run.py [--keep]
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

# (format, input in hex, the kind, the offset, the bytes needed, the message without the offset)
DECODE = [
    ("PureLabel", "0561", "short_input", 1, 4, "PureLabel.data: input ends: 5 bytes needed, 1 left"),
    ("PureLabel", "46" + "00" * 70, "invalid", 0, 0, "PureLabel.length: check failed: length <= 63"),
    ("DNSLabel", "40", "invalid", 0, 0, "DNSLabel.decode: unexpected label"),
    # the check is after the two bytes of the group: the last read before it is the second
    ("Frame", "0900", "invalid", 1, 0, "Frame.FIN: check failed: FIN == 1"),
    ("Fields", "", "short_input", 0, 1, "Fields.a: input ends: 1 byte needed, 0 left"),
    ("Fields", "0102", "short_input", 1, 1, "Fields.b: input ends: 2 bytes needed, 1 left"),
    ("Fields", "010203040506", "short_input", 3, 1, "Fields.c: input ends: 4 bytes needed, 3 left"),
    ("Fields", "01020304050607", "short_input", 7, 1, "Fields.x..y: input ends: 1 byte needed, 0 left"),
    # the range is not there yet; it is there and too short for Pair
    ("Range", "04000100", "short_input", 1, 1, "Range.p: input ends: the range needs 4 bytes, 3 left"),
    ("Range", "03000100", "invalid", 3, 0, "Pair.r: input ends: 2 bytes needed, 1 left"),
    # a field without a name
    ("Magic", "61", "short_input", 0, 1, "Magic: input ends: 2 bytes needed, 1 left"),
    ("Magic", "616301", "invalid", 0, 0, "Magic: Assertion failed"),
    ("Magic", "616205", "invalid", 2, 0, "Magic.n: check failed: n <= LIMIT"),
    # the offset is from the start of the input: after a range, in a range in a range, at an offset
    ("Ranges", "0502090901020000", "short_input", 6, 2, "Ranges.end: input ends: 4 bytes needed, 2 left"),
    ("Ranges", "050109090102000000000300", "invalid", 2, 0, "Inner.x: input ends: 2 bytes needed, 1 left"),
    ("Ranges", "050209090102000000090707", "short_input", 11, 1, "Ranges.far: subrange out of the input: 2 bytes at offset 11, but the input has 12"),
    ("Ranges", "050209090102000000030707", "OK", -1, 0, ""),
    # the fields after an array up to the end; of a count, the elements are the least that is missing
    ("Tail", "01", "short_input", 0, 1, "Tail.body: Input is too short for the fields after the array"),
    ("Tail", "0102", "OK", -1, 0, ""),
    ("TailCount", "0000000000000003", "short_input", 8, 1, "TailCount.body: Input is too short for the fields after the array"),
    ("TailCount", "000000000000000301020304", "short_input", 8, 2, "TailCount.body: Input is too short for the fields after the array"),
    ("TailRun", "0700", "short_input", 0, 1, "TailRun.body: Input is too short for the fields after the array"),
    ("TailRange", "010707", "invalid", 1, 0, "Tail.body: Input is too short for the fields after the array"),
    ("サンタ", "01020504", "invalid", 3, 0, "サンタ.decode: check failed: 合計() != 9"),
    # a length above the range of Int
    ("Huge", "ffffffffffffffff00", "invalid", 8, 0, "Huge.data: length out of range: -1"),
    # a field read from the bytes of another: they are at a known place, also two deep and in a list
    ("Body", "aa05 04 01020304", "OK", -1, 0, ""),
    ("Body", "aa05 04 010203", "short_input", 2, 1, "Body.body: input ends: 5 bytes needed, 4 left"),
    ("Body", "aa04 03 010203", "invalid", 5, 0, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    ("Body", "aa05 04 01020900", "invalid", 5, 0, "Leaf.b: check failed: b != 0x900"),
    ("Bodies", "02 aa050401020304 aa050401020900", "invalid", 13, 0, "Leaf.b: check failed: b != 0x900"),
    # data up to the end of the input ends with it
    ("Rest", "aa 0102 03", "short_input", 3, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    ("RestIn", "04 aa 0102 03", "invalid", 4, 0, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    # a range at an offset, up to the end of the whole input, inside of another range
    ("AtRestIn", "01 02 000100", "short_input", 4, 1, "Leaf.b: input ends: 2 bytes needed, 1 left"),
    # decode($data, $offset) counts from the start of the string
    ("Fields", "ffff 0102", "short_input", 3, 1, "Fields.b: input ends: 2 bytes needed, 1 left", 2),
]
# (format, the statements that set the value x, the kind, the message)
ENCODE = [
    ("PureLabel", "$x->length = 70; $x->data = str_repeat(\"\\0\", 70);", "value", "PureLabel.length: check failed: length <= 63"),
    ("PureLabel", "$x->length = 3; $x->data = \"\\0\\0\";", "value", "PureLabel.data: check failed: data.length == length"),
    ("DNSLabel", "$x->prefix = 5;", "value", "DNSLabel.prefix: does not fit in 2 bits"),
    ("DNSLabel", "$x->prefix = 3;", "value", "DNSLabel: the union holds another case than its condition chooses"),
    ("Range", "$x->n = 3;", "value", "Range.p: subrange length mismatch: expected 3, got 4"),
]
# the class of a format whose name is a word of PHP
CLASS: dict[str, str] = {}
KIND_CODES = {"unspecified": 0, "short_input": 1, "invalid": 2, "value": 3, "short_output": 4, "unsupported": 5}

MAIN = r"""<?php
declare(strict_types=1);
namespace Brgen;
set_error_handler(function (int $no, string $msg, string $file, int $line) {
    throw new \ErrorException($msg, 0, $no, $file, $line);
});
foreach (FILES as $f) {
    require __DIR__ . '/' . $f;
}
const CODES = KIND_CODES;

function show(callable $f): void
{
    $r = "OK -1 0 ";
    try {
        $f();
    } catch (BgnError $e) {
        $r = $e->kind() . " " . $e->offset() . " " . $e->needed() . " " . $e->getMessage();
        if ($e->path() !== "" && !\str_starts_with($e->getMessage(), $e->path() . ": ")) {
            $r .= " / the path " . $e->path() . " is not the start";
        }
        if ($e->getCode() !== CODES[$e->kind()]) {
            $r .= " / the code is " . $e->getCode();
        }
    } catch (\Throwable $e) {
        $r = "another error: " . \get_class($e) . ": " . $e->getMessage();
    }
    echo "CASE $r\n";
}

"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    php = shutil.which("php") or os.environ.get("PHP")
    if not php:
        sys.exit("no php: put it in PATH or in PHP")
    work = pl.Path(tempfile.mkdtemp(prefix="php_errors_"))
    fails = 0
    cases = []
    calls = []
    for format, data, kind, offset, needed, message, *at in DECODE:
        at = at[0] if at else 0
        cases.append((f"{format} {data}", f"{kind} {offset} {needed} " + (message + (f" (at offset {offset})" if offset >= 0 else "") if message else "")))
        calls.append(f'show(fn() => {CLASS.get(format, format)}::decode(\\hex2bin("{data.replace(" ", "")}"), {at}));')
    for format, values, kind, message in ENCODE:
        cases.append((f"{format} {values}", f"{kind} -1 0 {message}"))
        calls.append(f"show(function () {{ $x = new {format}(); {values} $x->encode(); }});")
    # new BgnError($message) and an exception of the user
    cases.append(("new BgnError", "unspecified -1 0 mine"))
    calls.append("show(function () { throw new BgnError('mine'); });")
    cases.append(("a \\LogicException of the user", "another error: LogicException: mine"))
    calls.append("show(function () { throw new \\LogicException('mine'); });")
    try:
        files = []
        for name, source in SOURCES.items():
            sp.run([WORK_DIR / "tool" / "ebmgen", "-i", WORK_DIR / source, "-o", work / "a.ebm"], check=True, capture_output=True)
            out = sp.run([WORK_DIR / "tool" / "ebm2php", "-i", work / "a.ebm"], check=True, capture_output=True).stdout
            (work / f"{name}.php").write_bytes(out)
            files.append(f"{name}.php")
        head = MAIN.replace("FILES", repr(files).replace("'", '"')).replace("KIND_CODES", "[" + ", ".join(f"'{k}' => {v}" for k, v in KIND_CODES.items()) + "]")
        (work / "main.php").write_text(head + "\n".join(calls) + "\n", encoding="utf-8")
        r = sp.run([php, work / "main.php"], cwd=work, capture_output=True, text=True, encoding="utf-8")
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
