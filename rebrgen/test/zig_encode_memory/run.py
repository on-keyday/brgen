#!/usr/bin/env python3
"""The memory of an object of ebm2zig after an encode: decode, encode, decode into the same object,
and free, under std's debug allocator, which panics on memory of another allocator and reports a leak.

`x :T(input = data)` makes the bytes of data in its encode, which has no allocator of the caller.

Usage (from rebrgen/, after the tools are built into tool/; zig 0.15 is in PATH):

    python test/zig_encode_memory/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent

SOURCE = """
format Pair:
    a :u16
    b :u16

format From:
    n :u8
    data :[n]u8
    p :Pair(input = data)

format FromFixed:
    n :u8
    data :[4]u8
    p :Pair(input = data)

format FromRest:
    n :u8
    data :[..]u8
    p :Pair(input = data)
"""

MAIN = """const std = @import("std");
const g = @import("gen.zig");

fn check(comptime T: type, comptime data: []const u8) !void {
    var gpa: std.heap.DebugAllocator(.{}) = .init;
    const allocator = gpa.allocator();
    {
        var x: T = .{};
        defer if (@typeInfo(@TypeOf(x.data)) != .array) x.data.deinit(allocator);
        var stream = std.io.fixedBufferStream(data);
        try x.decode(stream.reader(), allocator);
        var out: [64]u8 = undefined;
        var ws = std.io.fixedBufferStream(&out);
        try x.encode(ws.writer());
        if (!std.mem.eql(u8, ws.getWritten(), data)) return error.NotTheSame;
        const kept: []const u8 = if (@typeInfo(@TypeOf(x.data)) == .array) x.data[0..] else x.data.items;
        if (!std.mem.eql(u8, kept, data[1..])) return error.DataChanged;
        stream = std.io.fixedBufferStream(data);
        try x.decode(stream.reader(), allocator);
    }
    if (gpa.deinit() == .leak) return error.Leak;
}

pub fn main() !void {
    try check(g.From, "\\x04\\x00\\x01\\x00\\x02");
    try check(g.FromFixed, "\\x00\\x00\\x01\\x00\\x02");
    try check(g.FromRest, "\\x00\\x00\\x01\\x00\\x02");
    std.debug.print("OK\\n", .{});
}
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    zig = shutil.which("zig")
    if not zig:
        sys.exit("no zig in PATH")
    work = pl.Path(tempfile.mkdtemp(prefix="zig_encode_memory_"))
    try:
        (work / "a.bgn").write_text(SOURCE, encoding="utf-8")
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", work / "a.bgn", "-o", work / "a.ebm"], check=True, capture_output=True)
        out = sp.run([WORK_DIR / "tool" / "ebm2zig", "-i", work / "a.ebm"], check=True, capture_output=True).stdout
        (work / "gen.zig").write_bytes(out)
        (work / "main.zig").write_text(MAIN, encoding="utf-8")
        env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(work / "cache"), ZIG_LOCAL_CACHE_DIR=str(work / "cache"))
        r = sp.run([zig, "run", "main.zig"], cwd=work, capture_output=True, text=True, env=env)
        ok = r.returncode == 0 and "OK" in r.stderr
        print("all passed" if ok else f"failed (exit {r.returncode})\n{r.stderr[-3000:]}")
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
