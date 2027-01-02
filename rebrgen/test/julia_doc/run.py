#!/usr/bin/env python3
"""Runs the examples of the Julia output (web/doc/content/docs/rebrgen/julia_output.md) as they are written.

The .bgn between `<!-- julia_bgn begin -->` and its end is generated as frame.jl, and the code between
`<!-- julia_example begin -->` and its end (reader.jl) reads a stream cut at every place. What the page says of
decode, encode, the errors, the copies, the comparisons, the getters and setters and two files in one program
is checked, too. The program is run as it is and with --check-bounds=no (the page says the results are the same).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/julia_doc/run.py [--keep]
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
DOC = WORK_DIR.parent / "web" / "doc" / "content" / "docs" / "rebrgen" / "julia_output.md"
JULIA = shutil.which("julia") or os.environ.get("JULIA") or "julia"

# a second file in the same program, with the runtime of frame.jl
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

# @assert is not used: it may be removed
MAIN = r"""
include("frame.jl")
include("other.jl")
include("reader.jl")

using .Frame: Message, Kind_text, Kind_number
using .Reader: Stream, feed!

function check(c::Bool, what::String)
    c || error("failed: " * what)
end

function failure(data, pos = 1)
    try
        Frame.decode(Message, data, pos)
    catch e
        e isa Frame.BgnError && return e
        rethrow()
    end
    error("no failure")
end

function main()
    a = Message(kind = Kind_text, length = 5, body = Vector{UInt8}("hello"))
    b = Message(kind = Kind_number, length = 4, body = UInt8[1, 2, 3, 4])
    x = Frame.encode(a)
    y = Vector{UInt8}("head")
    check(Frame.encode!(y, b) === y && y[1:4] == Vector{UInt8}("head"), "encode! appends")
    y = y[5:end]
    stream = [x; y; x]

    v, next = Frame.decode(Message, [x; Vector{UInt8}("rest")])
    check(v == a && next == length(x) + 1, "decode")
    v, next = Frame.decode(Message, [Vector{UInt8}("rest"); x], 5)
    check(v == a && next == 5 + length(x), "decode from pos")
    check(Frame.decode(Message, codeunits("\x01\x00\x05hello"))[1] == a, "decode of codeunits")
    check(Frame.decode(Message, view(stream, length(x)+1:length(stream)))[1] == b, "decode of a view")

    e = failure(codeunits("\x01\x00\x05h"))
    check(e.kind == Frame.BgnErrorKind.shortInput && e.path == "Message.body" && e.offset == 3 && e.needed == 4, "shortInput")
    check(e.msg == "Message.body: input ends: 5 bytes needed, 1 left", "msg")
    # the offset is from the start of the input, with pos too
    f = failure(codeunits("xx\x01\x00\x05h"), 3)
    check(f.offset == 5 && f.needed == 4, "offset with pos")
    g = failure(codeunits("\x02\x00\x05hello"))
    check(g.kind == Frame.BgnErrorKind.invalid && g.path == "Message.length" && g.offset == -1 && g.needed == 0, "invalid")

    c = Frame.bgncopy(a)
    c.length = 4
    try
        Frame.encode(c)
        check(false, "encode of a wrong length")
    catch e
        e isa Frame.BgnError || rethrow()
        check(e.kind == Frame.BgnErrorKind.value && e.offset == -1, "value")
    end
    d = Message()
    check(Frame.set_body!(d, UInt8[1, 2, 3]) && d.length == 3, "setter")
    check(!Frame.set_body!(d, zeros(UInt8, 0x10000)), "setter of a long value")

    # a value that the enum has no name for
    m = Frame.decode(Message, UInt8[9, 0, 0])[1]
    check(Int(m.kind) == 9 && Integer(m.kind) == 0x09 && m.kind == Frame.Kind(9), "unnamed enum value")
    check(repr(m.kind) == "Frame.Kind(9)" || repr(m.kind) == "Kind(9)", "show of an unnamed value: " * repr(m.kind))
    check(repr(Kind_text) == "Kind_text", "show of a member: " * repr(Kind_text))
    check(Message().kind == Frame.Kind(0), "default of an enum")

    # == and hash are by the fields
    check(Frame.decode(Message, x)[1] == a && hash(Frame.decode(Message, x)[1]) == hash(a), "== and hash")
    check(length(Set([a, Frame.bgncopy(a), b])) == 2, "Set")

    # the decoded value does not share the input; `=` shares, bgncopy does not
    input = copy(x)
    m = Frame.decode(Message, input)[1]
    input[4] = UInt8('j')
    check(m.body == Vector{UInt8}("hello"), "decode copies")
    shared = m
    copied = Frame.bgncopy(m)
    shared.body[1] = UInt8('j')
    check(m.body == Vector{UInt8}("jello") && copied.body == Vector{UInt8}("hello"), "= shares, bgncopy copies")

    # two files in one program: one BgnError
    check(Other.BgnError === Frame.BgnError, "one BgnError")
    o, n = Other.decode(Other.Other, UInt8[0, 1, UInt8('x'), 0, 0, 0, 1, 0, 0, 0, 2])
    check(n == 12 && o.c == UInt32[1, 2] && length(Other.encode(o)) == 11, "other")
    try
        Other.decode(Other.Other, UInt8[0, 5])
        check(false, "other short")
    catch e
        e isa Frame.BgnError || rethrow()
        check(e.kind == Frame.BgnErrorKind.shortInput && e.path == "Other.b", "other short")
    end
    # a format that holds itself: `=` shares it, bgncopy does not
    ch = Other.decode(Other.Chain, UInt8[255, 7])[1]
    check(Other.next(ch) !== nothing && Other.next(ch).value == 7, "chain")
    shared = ch
    copied = Other.bgncopy(ch)
    Other.next(shared).value = 8
    check(Other.next(ch).value == 8 && Other.next(copied).value == 7, "chain copy")
    # a constant of the file
    check(Other.DOUBLE == 6 && isconst(Other, :DOUBLE), "constant")
    # a field in a condition
    op = Other.decode(Other.Opt, UInt8[1, 0, 5])[1]
    check(Other.a(op) == 5 && Other.b(op) === nothing, "getter")
    p = Other.Opt()
    check(!Other.set_a!(p, 0x0003), "setter before the tag")
    p.tag = 1
    check(Other.set_a!(p, 0x0003) && Other.encode(p) == UInt8[1, 0, 3], "setter")

    for size in 1:length(stream)
        r = Stream()
        got = Message[]
        for p in 1:size:length(stream)
            append!(got, feed!(r, view(stream, p:min(p + size - 1, length(stream)))))
        end
        check(got == [a, b, a], "feed")
    end
    r = Stream()
    try
        feed!(r, codeunits("\x02\x00\x05hello"))
        check(false, "feed invalid")
    catch e
        e isa Frame.BgnError || rethrow()
        check(e.kind == Frame.BgnErrorKind.invalid, "feed invalid")
    end
    # a message that is not all there is kept
    s = Stream()
    check(isempty(feed!(s, UInt8[1, 255, 255])), "kept")
    # and is read when the rest comes
    check(length(feed!(s, zeros(UInt8, 0xffff))) == 1, "rest")
    println("all passed")
end

main()
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    text = DOC.read_text(encoding="utf-8")
    parts = {}
    for name in ("julia_bgn", "julia_example"):
        m = re.search(rf"<!-- {name} begin -->\s*```\w*\n(.*?)```\s*<!-- {name} end -->", text, re.S)
        if not m:
            print(f"no {name} in {DOC}")
            return 1
        parts[name] = m.group(1)
    work = pl.Path(tempfile.mkdtemp(prefix="julia_doc_"))
    try:
        (work / "frame.bgn").write_text(parts["julia_bgn"], encoding="utf-8")
        (work / "other.bgn").write_text(OTHER, encoding="utf-8")
        (work / "reader.jl").write_text(parts["julia_example"], encoding="utf-8")
        (work / "main.jl").write_text(MAIN, encoding="utf-8")
        for name, flags in (("frame", ["--module-name", "Frame"]), ("other", ["--module-name", "Other", "--runtime-module", "..Frame"])):
            sp.run([TOOLS / "ebmgen", "-i", work / f"{name}.bgn", "-o", work / f"{name}.ebm"], check=True, capture_output=True)
            sp.run([TOOLS / "ebm2julia", *flags, "-i", work / f"{name}.ebm", "-o", work / f"{name}.jl"], check=True, capture_output=True)
        for flags in ([], ["--check-bounds=no"]):
            c = [JULIA, "--startup-file=no", *flags, "main.jl"]
            r = sp.run(c, cwd=work, capture_output=True, text=True)
            if r.returncode != 0:
                print(f"{' '.join(map(str, c))} failed\n{(r.stdout + r.stderr)[-3000:]}")
                return 1
            print(("--check-bounds=no: " if flags else "") + r.stdout.strip())
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())
