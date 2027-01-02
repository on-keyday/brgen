#!/usr/bin/env python3
"""Runs the examples of the D output (web/doc/content/docs/rebrgen/d_output.md) as they are written.

The .bgn between `<!-- d_bgn begin -->` and its end is generated as frame.d, and the code between
`<!-- d_example begin -->` and its end (reader.d) reads a stream cut at every place. What the page says of
decode, encode, the errors, the copies, the getters and setters and two files in one program is checked, too.
The program is compiled as it is and with -release -boundscheck=off (the page says the results are the same).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/d_doc/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))
DOC = WORK_DIR.parent / "web" / "doc" / "content" / "docs" / "rebrgen" / "d_output.md"
LDC2 = shutil.which("ldc2") or os.environ.get("LDC2") or "ldc2"

# a second file in the same program, with the runtime of frame.d
OTHER = """
format Other:
    a :u16
    b :[a]u8
    c :[2]u32

format Chain:
    value :u8
    if value == 255:
        next :Chain

BASE ::= 3
DOUBLE ::= BASE * 2

format Opt:
    tag :u8
    if tag == 1:
        a :u16
    else:
        b :u8
"""

# asserts are not used: -release removes them
MAIN = r"""
import frame, other, reader;

ubyte[] bytesOf(string s) { return cast(ubyte[]) s.dup; }

BgnException failure(string data, size_t pos = 0) {
    try {
        Message.decode(bytesOf(data), pos);
    }
    catch (BgnException e) {
        return e;
    }
    assert(false);
}

void check(bool c, string what, size_t line = __LINE__) {
    import std.conv : to;
    if (!c) throw new Exception("failed: " ~ what ~ " at line " ~ line.to!string);
}

void main() {
    import std.stdio : writeln;
    auto a = Message(kind: Kind.text, length: 5, body_: bytesOf("hello"));
    auto b = Message(kind: Kind.number, length: 4, body_: [ubyte(1), ubyte(2), ubyte(3), ubyte(4)]);
    const x = a.encode();
    auto y = bytesOf("head");
    b.encodeTo(y);
    check(y[0 .. 4] == bytesOf("head"), "encodeTo appends");
    y = y[4 .. $];
    const stream = x ~ y ~ x;

    check(Message.decode(x ~ bytesOf("rest")) == a, "decode");
    size_t pos = 4;
    check(Message.decodeNext(bytesOf("rest") ~ x, pos) == a && pos == 4 + x.length, "decodeNext");
    check(Message.decode(bytesOf("\x01\x00\x05hello")) == a, "decode of a string");
    // a const value encodes
    const ca = a;
    check(ca.encode() == x, "const encode");
    immutable ia = Message(kind: Kind.text, length: 0);
    check(ia.encode() == [ubyte(1), ubyte(0), ubyte(0)], "immutable encode");

    {
        auto e = failure("\x01\x00\x05h");
        check(e.kind == BgnErrorKind.shortInput && e.path == "Message.body" && e.offset == 3 && e.needed == 4, "shortInput");
        check(e.msg == "Message.body: input ends: 5 bytes needed, 1 left", "msg");
        // the offset is from the start of the input, with pos too
        auto f = failure("xx\x01\x00\x05h", 2);
        check(f.offset == 5 && f.needed == 4, "offset with pos");
        auto g = failure("\x02\x00\x05hello");
        check(g.kind == BgnErrorKind.invalid && g.path == "Message.length" && g.offset == -1 && g.needed == 0, "invalid");
    }
    {
        auto c = a;
        c.length = 4;
        try {
            c.encode();
            check(false, "encode of a wrong length");
        }
        catch (BgnException e) {
            check(e.kind == BgnErrorKind.value && e.offset == -1, "value");
        }
        auto d = Message();
        check(d.set_body_([ubyte(1), ubyte(2), ubyte(3)]) && d.length == 3, "setter");
        check(!d.set_body_(new ubyte[](0x10000)), "setter of a long value");
    }
    // a value that the enum has no name for
    {
        auto m = Message.decode(bytesOf("\x09\x00\x00"));
        check(cast(ubyte) m.kind == 9 && m.kind == cast(Kind) 9, "unnamed enum value");
    }
    // the decoded value does not share the input; `=` shares a slice, bgnCopy does not
    {
        auto input = x.dup;
        auto m = Message.decode(input);
        input[3] = 'j';
        check(m.body_ == bytesOf("hello"), "decode copies");
        auto shared_ = m;
        auto copied = bgnCopy(m);
        shared_.body_[0] = 'j';
        check(m.body_ == bytesOf("jello") && copied.body_ == bytesOf("hello"), "= shares, bgnCopy copies");
    }
    // two files in one program: one BgnException
    {
        size_t n = 0;
        auto o = Other.decodeNext(bytesOf("\x00\x01x\x00\x00\x00\x01\x00\x00\x00\x02"), n);
        check(n == 11 && o.c == [1u, 2u] && o.encode().length == 11, "other");
        try {
            Other.decode(bytesOf("\x00\x05"));
            check(false, "other short");
        }
        catch (BgnException e) {
            check(e.kind == BgnErrorKind.shortInput && e.path == "Other.b", "other short");
        }
    }
    // a format that holds itself is a pointer: `=` shares it, bgnCopy does not
    {
        auto c = Chain.decode(bytesOf("\xff\x07"));
        check(c.next() !is null && c.next().value == 7, "chain");
        auto shared_ = c;
        auto copied = bgnCopy(c);
        shared_.next().value = 8;
        check(c.next().value == 8 && copied.next().value == 7, "chain copy");
    }
    // a constant of the file is known when compiled, and cannot be changed
    static assert(DOUBLE == 6);
    static assert(!__traits(compiles, { DOUBLE = 7; }));
    // a field in a condition
    {
        auto o = Opt.decode([ubyte(1), ubyte(0), ubyte(5)]);
        check(o.a().has && o.a().value == 5 && !o.b().has, "getter");
        auto p = Opt();
        check(!p.set_a(3), "setter before the tag");
        p.tag = 1;
        check(p.set_a(3) && p.encode() == [ubyte(1), ubyte(0), ubyte(3)], "setter");
    }
    foreach (size; 1 .. stream.length + 1) {
        Reader r;
        Message[] got;
        for (size_t p = 0; p < stream.length; p += size) {
            const n = size < stream.length - p ? size : stream.length - p;
            got ~= r.feed(stream[p .. p + n]);
        }
        check(got == [a, b, a], "feed");
    }
    {
        Reader r;
        try {
            r.feed(bytesOf("\x02\x00\x05hello"));
            check(false, "feed invalid");
        }
        catch (BgnException e) {
            check(e.kind == BgnErrorKind.invalid, "feed invalid");
        }
        // a message that is not all there is kept
        Reader s;
        check(s.feed([ubyte(1), ubyte(255), ubyte(255)]).length == 0, "kept");
        // and is read when the rest comes
        check(s.feed(new ubyte[](0xffff)).length == 1, "rest");
    }
    writeln("all passed");
}
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    text = DOC.read_text(encoding="utf-8")
    parts = {}
    for name in ("d_bgn", "d_example"):
        m = re.search(rf"<!-- {name} begin -->\s*```\w*\n(.*?)```\s*<!-- {name} end -->", text, re.S)
        if not m:
            print(f"no {name} in {DOC}")
            return 1
        parts[name] = m.group(1)
    work = pl.Path(tempfile.mkdtemp(prefix="d_doc_"))
    try:
        (work / "frame.bgn").write_text(parts["d_bgn"], encoding="utf-8")
        (work / "other.bgn").write_text(OTHER, encoding="utf-8")
        (work / "reader.d").write_text(parts["d_example"], encoding="utf-8")
        (work / "main.d").write_text(MAIN, encoding="utf-8")
        for name, flags in (("frame", []), ("other", ["--runtime-module", "frame"])):
            sp.run([TOOLS / "ebmgen", "-i", work / f"{name}.bgn", "-o", work / f"{name}.ebm"], check=True, capture_output=True)
            sp.run([TOOLS / "ebm2d", *flags, "-i", work / f"{name}.ebm", "-o", work / f"{name}.d"], check=True, capture_output=True)
        for release in ([], ["-release", "-boundscheck=off"]):
            command = [LDC2, *release, "-of=main", "main.d", "frame.d", "other.d", "reader.d"]
            for c in (command, ["./main"]):
                r = sp.run(c, cwd=work, capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"{' '.join(map(str, c))} failed\n{(r.stdout + r.stderr)[-3000:]}")
                    return 1
            print(("-release -boundscheck=off: " if release else "") + r.stdout.strip())
            for o in work.glob("*.o"):
                o.unlink()
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())
