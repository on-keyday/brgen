#!/usr/bin/env python3
"""Checks which error of ebm2zig a failed decode or encode gives (ADR 0074): error.EndOfStream where more
input may help (short input), error.ValidationFailed where the data are wrong (invalid) or the value does
not fit (value, in an encode), error.Unsupported for a form that the generated code cannot do yet.

The formats and the inputs are those of exception_errors (test/exception_errors/probe.bgn), as in
ts_errors. An error set carries no data, so only the name is checked.

Usage (from rebrgen/, after the tools are built into tool/; zig 0.15 is in PATH):

    python test/zig_errors/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
PROBE = WORK_DIR / "test/exception_errors/probe.bgn"
SHORT = "EndOfStream"
WRONG = "ValidationFailed"

# (format, input in hex, the error or OK)
DECODE = [
    ("Fields", "", SHORT),
    ("Fields", "0102", SHORT),
    ("Fields", "01020304050607", SHORT),
    # the range is not there yet; it is there and too short for Pair
    ("Range", "04000100", SHORT),
    ("Range", "03000100", WRONG),
    ("Magic", "61", SHORT),
    ("Magic", "616301", WRONG),
    ("Magic", "616205", WRONG),
    ("Ranges", "0502090901020000", SHORT),
    ("Ranges", "050109090102000000000300", WRONG),
    # a range at an offset after the end of the input: more input may help
    ("Ranges", "050209090102000000090707", SHORT),
    ("Ranges", "050209090102000000030707", "OK"),
    # the fields after an array up to the end are too short: more input may help
    ("Tail", "01", SHORT),
    ("Tail", "0102", "OK"),
    ("TailCount", "0000000000000003", SHORT),
    ("TailCount", "000000000000000301020304", SHORT),
    ("TailRun", "0700", SHORT),
    # the same inside a range of a known length: the data are wrong
    ("TailRange", "010707", WRONG),
    ("Body", "aa05 04 01020304", "OK"),
    ("Body", "aa05 04 010203", SHORT),
    ("Body", "aa04 03 010203", WRONG),
    ("Body", "aa05 04 01020900", WRONG),
    ("Rest", "aa 0102 03", SHORT),
    ("RestIn", "04 aa 0102 03", WRONG),
    ("AtRestIn", "01 02 000100", SHORT),
    # a range at an offset after the end of the input, up to its end: more input may help
    ("AtRest", "ff 00 0102", SHORT),
    # an offset of a range before the start of the input: the data are wrong
    ("Before", "ff 01", WRONG),
    ("Before", "01 02", "OK"),
    # arithmetic on values of the input that overflows its type: the data are wrong, no panic
    ("ArithLen", "07 aabb", "OK"),
    ("ArithLen", "03 aabb", WRONG),
    ("ArithSub", "01 02", WRONG),
    ("ArithAdd", "ff 02", WRONG),
    ("ArithMul", "10 10", WRONG),
    ("ArithMul", "02 02", "OK"),
    ("ArithShift", "01 02", "OK"),
    ("ArithShift", "01 09", WRONG),
    ("ArithAdd64", "ffffffffffffffff 0000000000000002", WRONG),
]

# (format, input in hex that decodes, a change of the decoded value (Zig, of `x`), the error of the encode or OK)
ENCODE = [
    ("Range", "04 00010002", "", "OK"),
    # fewer / more bytes than the length of the range: the value does not fit
    ("Range", "04 00010002", "x.n = 5;", WRONG),
    ("Range", "04 00010002", "x.n = 3;", WRONG),
    # a range at an offset cannot be written yet
    ("Ranges", "050209090102000000030707", "", "Unsupported"),
]

# the formats of this test, after those of probe.bgn
BEFORE = """
format Before:
    at :i8
    x :[1]u8(input = input.subrange(1, at))

format ArithLen:
    n :u8
    x :[n - 5]u8

format ArithSub:
    a :u8
    b :u8
    a - b < 200

format ArithAdd:
    a :u8
    b :u8
    a + b > 3

format ArithMul:
    a :u8
    b :u8
    a * b > 3

format ArithShift:
    a :u8
    b :u8
    (a << b) > 3

format ArithAdd64:
    a :u64
    b :u64
    a + b > 3
"""

MAIN = """const std = @import("std");
const g = @import("probe.zig");

fn hex(comptime s: []const u8) [s.len / 2]u8 {
    var r: [s.len / 2]u8 = undefined;
    _ = std.fmt.hexToBytes(&r, s) catch unreachable;
    return r;
}

fn show(comptime T: type, comptime data: []const u8, allocator: std.mem.Allocator) void {
    const bytes = hex(data);
    var stream = std.io.fixedBufferStream(&bytes);
    var x: T = .{};
    if (x.decode(stream.reader(), allocator)) |_| {
        std.debug.print("CASE OK\\n", .{});
    } else |err| {
        std.debug.print("CASE {s}\\n", .{@errorName(err)});
    }
}

fn encode(comptime T: type, comptime data: []const u8, comptime change: fn (*T) void, allocator: std.mem.Allocator) void {
    const bytes = hex(data);
    var stream = std.io.fixedBufferStream(&bytes);
    var x: T = .{};
    x.decode(stream.reader(), allocator) catch |err| {
        std.debug.print("CASE decode {s}\\n", .{@errorName(err)});
        return;
    };
    change(&x);
    var out: [256]u8 = undefined;
    var ws = std.io.fixedBufferStream(&out);
    if (x.encode(ws.writer())) |_| {
        std.debug.print("CASE OK\\n", .{});
    } else |err| {
        std.debug.print("CASE {s}\\n", .{@errorName(err)});
    }
}

pub fn main() void {
    var arena = std.heap.ArenaAllocator.init(std.heap.page_allocator);
    defer arena.deinit();
    const allocator = arena.allocator();
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    zig = shutil.which("zig")
    if not zig:
        sys.exit("no zig in PATH")
    work = pl.Path(tempfile.mkdtemp(prefix="zig_errors_"))
    fails = 0
    try:
        # without the names that are not ASCII: from the comment before them up to the next format
        text = PROBE.read_text(encoding="utf-8")
        source = work / "probe.bgn"
        source.write_text(text[:text.index("# names that are not ASCII")] + text[text.index("format Inner:"):] + BEFORE, encoding="utf-8")
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", source, "-o", work / "probe.ebm"], check=True, capture_output=True)
        out = sp.run([WORK_DIR / "tool" / "ebm2zig", "-i", work / "probe.ebm"], check=True, capture_output=True).stdout
        (work / "probe.zig").write_bytes(out)
        calls = [f'    show(g.{format}, "{data.replace(" ", "")}", allocator);' for format, data, _ in DECODE]
        calls += [f'    encode(g.{format}, "{data.replace(" ", "")}", struct {{ fn f(x: *g.{format}) void {{ {change or "_ = x;"} }} }}.f, allocator);'
                  for format, data, change, _ in ENCODE]
        (work / "main.zig").write_text(MAIN + "\n".join(calls) + "\n}\n", encoding="utf-8")
        env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(work / "cache"), ZIG_LOCAL_CACHE_DIR=str(work / "cache"))
        r = sp.run([zig, "run", "main.zig"], cwd=work, capture_output=True, text=True, env=env)
        got = [line[5:] for line in r.stderr.splitlines() if line.startswith("CASE ")]
        cases = [(f"{format} {data}", want) for format, data, want in DECODE]
        cases += [(f"encode {format} {data} {change}".rstrip(), want) for format, data, change, want in ENCODE]
        for i, (name, want) in enumerate(cases):
            line = got[i] if i < len(got) else "(nothing)"
            ok = line == want
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{name}: {line}" + ("" if ok else f"   want: {want}"))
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
