#!/usr/bin/env python3
"""A reader that fails, for the languages that read from a stream (ADR 0074).

The error of a reader is not one of the data: it comes out of the decode as it is, also when the
read is one inside of a range. What is read there is only what is at an offset of the whole input
(at_offset.bgn): the bytes of any other range are read before the decode goes into it. Go reads
a range as it comes, so there the reader fails inside of Sub too.

Three readers give some bytes and then fail: with a lost connection, with the error that also means
a short input, or with neither (the input just ends). In AtIn the failing read is inside of a range,
in Sub (range.bgn) it is the read of the range itself.

    python test/range_short/failing_reader.py [-l python,ruby,rust,zig,go]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
TOOLS = HERE.parent.parent / "tool"
EXE = ".exe" if os.name == "nt" else ""
SUB = "0400"            # Sub: 4 bytes, of which one is there
AT_IN = "0204030001"    # AtIn: in a range of 2 bytes, 4 bytes at the offset 3, of which two are there

PYTHON = """
import io, sys
sys.path.insert(0, sys.argv[1])
import range as r, at_offset as o
class Failing(io.RawIOBase):
    def __init__(self, data, error):
        self.data, self.error = data, error
    def seekable(self):
        return False
    def read(self, size=-1):
        if not self.data:
            if self.error:
                raise self.error
            return b""
        part, self.data = self.data[:1], self.data[1:]
        return part
class Reader(Failing):
    # read(n) of a buffered stream: n bytes, fewer only at the end
    def read(self, size=-1):
        out = b""
        while len(out) < size:
            part = Failing.read(self)
            if not part:
                break
            out += part
        return out
for name, format, data in (("Sub", r.Sub, "%SUB%"), ("AtIn", o.AtIn, "%AT_IN%")):
    for kind, error in (("lost", ConnectionResetError("lost")), ("eof", EOFError("of the reader")), ("end", None)):
        try:
            format().decode(Reader(bytes.fromhex(data), error))
            print(name, kind, "decoded")
        except Exception as e:
            print(name, kind, "short" if isinstance(e, EOFError) else "lost" if isinstance(e, ConnectionResetError) else "wrong: " + repr(e))
"""

RUBY = """
$LOAD_PATH.unshift(ARGV[0])
require "range_rb"
require "at_offset_rb"
class Reader
  def initialize(data, error)
    @data, @error = data, error
  end
  def read(size = nil)
    out = "".b
    while size.nil? || out.bytesize < size
      if @data.empty?
        raise @error if @error
        break
      end
      out << @data.slice!(0, 1)
    end
    return nil if out.empty? && !size.nil? && size > 0
    out
  end
end
[["Sub", Sub, "%SUB%"], ["AtIn", AtIn, "%AT_IN%"]].each do |name, format, data|
  [["lost", Errno::ECONNRESET.new], ["eof", EOFError.new("of the reader")], ["end", nil]].each do |kind, error|
    begin
      format.new.decode(Reader.new([data].pack("H*"), error))
      puts "#{name} #{kind} decoded"
    rescue EOFError
      puts "#{name} #{kind} short"
    rescue Errno::ECONNRESET
      puts "#{name} #{kind} lost"
    rescue StandardError => e
      puts "#{name} #{kind} wrong: #{e.inspect}"
    end
  end
end
"""

RUST = """
#[allow(warnings)]
mod range { include!(concat!(env!("GENERATED"), "/range.rs")); }
#[allow(warnings)]
mod at_offset { include!(concat!(env!("GENERATED"), "/at_offset.rs")); }
use std::io::ErrorKind;
struct Reader(Vec<u8>, Option<ErrorKind>);
impl std::io::Read for Reader {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        if self.0.is_empty() {
            return self.1.map_or(Ok(0), |kind| Err(kind.into()));
        }
        buf[0] = self.0.remove(0);
        Ok(1)
    }
}
// what the decode says: a short input, or the error of the reader as it is
fn say<E: std::error::Error>(short: bool, e: &E) -> String {
    if short {
        return "short".into();
    }
    match e.source().and_then(|s| s.downcast_ref::<std::io::Error>()).map(|e| e.kind()) {
        Some(ErrorKind::ConnectionReset) => "lost".into(),
        _ => format!("wrong: {:?}", e),
    }
}
fn main() {
    for (name, error) in [("lost", Some(ErrorKind::ConnectionReset)), ("eof", Some(ErrorKind::UnexpectedEof)), ("end", None)] {
        match range::Sub::default().decode(&mut Reader(vec!%SUB%, error)) {
            Err(e) => println!("Sub {} {}", name, say(e.kind() == range::BgnErrorKind::ShortInput, &e)),
            other => println!("Sub {} {:?}", name, other),
        }
    }
    for (name, error) in [("lost", Some(ErrorKind::ConnectionReset)), ("eof", Some(ErrorKind::UnexpectedEof)), ("end", None)] {
        match at_offset::AtIn::default().decode(&mut Reader(vec!%AT_IN%, error)) {
            Err(e) => println!("AtIn {} {}", name, say(e.kind() == at_offset::BgnErrorKind::ShortInput, &e)),
            other => println!("AtIn {} {:?}", name, other),
        }
    }
}
"""

ZIG = """
const std = @import("std");
const range = @import("range.zig");
const at_offset = @import("at_offset.zig");
const Failing = struct {
    data: []const u8,
    failure: ?anyerror,
    const Reader = std.io.GenericReader(*Failing, anyerror, read);
    fn read(self: *Failing, buf: []u8) anyerror!usize {
        if (self.data.len == 0) return if (self.failure) |e| e else 0;
        if (buf.len == 0) return 0;
        buf[0] = self.data[0];
        self.data = self.data[1..];
        return 1;
    }
};
fn say(format: []const u8, kind: []const u8, result: anyerror!void) void {
    const text = if (result) |_| "decoded" else |e| switch (e) {
        error.EndOfStream => "short",
        error.ConnectionResetByPeer => "lost",
        else => "wrong",
    };
    std.debug.print("{s} {s} {s}\\n", .{ format, kind, text });
}
pub fn main() void {
    const kinds = [_][]const u8{ "lost", "eof", "end" };
    const failures = [_]?anyerror{ error.ConnectionResetByPeer, error.EndOfStream, null };
    for (kinds, failures) |kind, failure| {
        var arena = std.heap.ArenaAllocator.init(std.heap.page_allocator);
        defer arena.deinit();
        var sub_source = Failing{ .data = &%SUB%, .failure = failure };
        var sub_reader = Failing.Reader{ .context = &sub_source };
        var sub: range.Sub = .{};
        say("Sub", kind, sub.decode(&sub_reader, arena.allocator()));
        var at_source = Failing{ .data = &%AT_IN%, .failure = failure };
        var at_reader = Failing.Reader{ .context = &at_source };
        var at: at_offset.AtIn = .{};
        say("AtIn", kind, at.decode(&at_reader, arena.allocator()));
    }
}
"""

GO = """
package main

import (
	"errors"
	"failing/at_offset"
	"failing/ranges"
	"fmt"
	"io"
	"syscall"
)

// one byte at a time, then the error
type failing struct {
	data []byte
	err  error
}

func (f *failing) Read(p []byte) (int, error) {
	if len(f.data) == 0 {
		return 0, f.err
	}
	n := copy(p[:min(1, len(p))], f.data)
	f.data = f.data[n:]
	return n, nil
}

func say(format, kind string, err error) {
	text := "wrong"
	switch {
	case err == nil:
		text = "decoded"
	case errors.Is(err, syscall.ECONNRESET):
		text = "lost"
	case errors.Is(err, io.ErrUnexpectedEOF):
		text = "short"
	}
	fmt.Println(format, kind, text)
}

func main() {
	for _, c := range []struct {
		kind string
		err  error
	}{{"lost", syscall.ECONNRESET}, {"eof", io.ErrUnexpectedEOF}, {"end", io.EOF}} {
		say("Sub", c.kind, (&ranges.Sub{}).Read(&failing{[]byte{%SUB%}, c.err}))
		say("AtIn", c.kind, (&at_offset.AtIn{}).Read(&failing{[]byte{%AT_IN%}, c.err}))
	}
}
"""

WANT = sorted(f"{format} {line}" for format in ("Sub", "AtIn") for line in ("lost lost", "eof short", "end short"))


def fill(text: str, spell) -> str:
    return text.replace("%SUB%", spell(SUB)).replace("%AT_IN%", spell(AT_IN))


def run(cmd: list, env: dict) -> str:
    p = sp.run([str(c) for c in cmd], capture_output=True, text=True, env=env)
    if p.returncode != 0:
        raise RuntimeError("{} failed:\n{}".format(cmd[0], (p.stdout + p.stderr)[:1500]))
    return p.stdout + p.stderr


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default="python,ruby,rust,zig,go")
    parser.add_argument("--keep", action="store_true", help="keep the generated code and the programs")
    args = parser.parse_args()
    env = {**os.environ, "LD_LIBRARY_PATH": str(TOOLS) + os.pathsep + os.environ.get("LD_LIBRARY_PATH", "")}
    work = pl.Path(tempfile.mkdtemp(prefix="failing_reader_"))
    files = {"python": "{}.py", "ruby": "{}_rb.rb", "rust": "{}.rs", "zig": "{}.zig", "go": "{}/code.go"}
    listed = lambda h: "[" + ", ".join(str(b) for b in bytes.fromhex(h)) + "]"
    failed = 0
    for source in ("range", "at_offset"):
        run([TOOLS / f"ebmgen{EXE}", "-i", HERE / f"{source}.bgn", "-o", work / f"{source}.ebm"], env)
    for language in args.languages.split(","):
        try:
            for source in ("range", "at_offset"):
                target, options = source, []
                if language == "go":  # a package for each, as both have a Pair; `range` is a keyword
                    target = {"range": "ranges"}.get(source, source)
                    options = [f"--package={target}"]
                    (work / target).mkdir()
                code = sp.run([str(TOOLS / f"ebm2{language}{EXE}"), "-i", str(work / f"{source}.ebm"), *options], capture_output=True, env=env, check=True).stdout
                (work / files[language].format(target)).write_bytes(code)
            if language == "python":
                (work / "main.py").write_text(fill(PYTHON, str))
                output = run([sys.executable, work / "main.py", work], env)
            elif language == "ruby":
                (work / "main.rb").write_text(fill(RUBY, str))
                output = run(["ruby", work / "main.rb", work], env)
            elif language == "rust":
                (work / "main.rs").write_text(fill(RUST, listed))
                run(["rustc", "--edition=2021", work / "main.rs", "-o", work / f"rust{EXE}"], {**env, "GENERATED": work.as_posix()})
                output = run([work / f"rust{EXE}"], env)
            elif language == "go":
                (work / "main.go").write_text(fill(GO, lambda h: listed(h)[1:-1]))
                (work / "go.mod").write_text("module failing\n\ngo 1.24\n")
                output = run(["go", "run", "-C", work, "."], env)
            else:
                (work / "main.zig").write_text(fill(ZIG, lambda h: "[_]u8{" + listed(h)[1:-1] + "}"))
                run(["zig", "build-exe", work / "main.zig", f"-femit-bin={work / f'zig{EXE}'}", "--cache-dir", work / "cache"], env)
                output = run([work / f"zig{EXE}"], env)
            got = sorted(output.split("\n")[:-1])
            if got == WANT:
                print("PASS", language)
            else:
                failed += 1
                print("FAIL", language, "\n  got ", got, "\n  want", WANT)
        except (RuntimeError, sp.CalledProcessError) as e:
            failed += 1
            print("FAIL", language, e)
    if args.keep:
        print("kept:", work)
    else:
        shutil.rmtree(work)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
