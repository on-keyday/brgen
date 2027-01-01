#!/usr/bin/env python3
"""Runs the examples of the Nim output (web/doc/content/docs/rebrgen/nim_output.md) as they are written.

The .bgn between `<!-- nim_bgn begin -->` and its end is generated as frame.nim, and the code between
`<!-- nim_example begin -->` and its end (reader.nim) reads a stream cut at every place. What the page says of
decode, encode, the errors, the copies and two files in one program is checked, too. Each program is compiled
as it is and with -d:danger (the page says the results are the same).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/nim_doc/run.py [--keep]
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
DOC = WORK_DIR.parent / "web" / "doc" / "content" / "docs" / "rebrgen" / "nim_output.md"
NIM = shutil.which("nim") or os.environ.get("NIM") or "nim"

# a second file in the same program, with the runtime of frame.nim
OTHER = """
format Other:
    a :u16
    b :[a]u8
    c :[2]u32

format Chain:
    value :u8
    if value == 255:
        next :Chain
"""

MAIN = r"""
import frame, other, reader

proc bytesOf(s: string): seq[byte] = @(s.toOpenArrayByte(0, s.len - 1))

let a = Message(kind: Kind_text, length: 5, body: bytesOf("hello"))
let b = Message(kind: Kind_number, length: 4, body: @[1'u8, 2, 3, 4])
let x = a.encode()
var y = bytesOf("head")
b.encodeTo(y)
doAssert y[0 ..< 4] == bytesOf("head")
y = y[4 .. ^1]
let stream = x & y & x

doAssert Message.decode(x & bytesOf("rest")) == (a, x.len)
doAssert Message.decode(bytesOf("rest") & x, 4) == (a, 4 + x.len)
doAssert Message.decode("\x01\x00\x05hello") == (a, 8)

proc failure(data: string, pos = 0): ref BgnError =
  try:
    discard Message.decode(data, pos)
  except BgnError as e:
    return e
  doAssert false

block:
  let e = failure("\x01\x00\x05h")
  doAssert e.kind == bekShortInput and e.path == "Message.body" and e.offset == 3 and e.needed == 4
  doAssert e.msg == "Message.body: input ends: 5 bytes needed, 1 left"
  # the offset is from the start of the input, with pos too
  let f = failure("xx\x01\x00\x05h", 2)
  doAssert f.offset == 5 and f.needed == 4
  let g = failure("\x02\x00\x05hello")
  doAssert g.kind == bekInvalid and g.path == "Message.length" and g.offset == -1 and g.needed == 0

block:
  var c = a
  c.length = 4
  try:
    discard c.encode()
    doAssert false
  except BgnError as e:
    doAssert e.kind == bekValue and e.offset == -1
  var d = Message()
  doAssert d.set_body(@[1'u8, 2, 3]) and d.length == 3
  doAssert not d.set_body(newSeq[byte](0x10000))

# a value that the enum has no name for
block:
  let (m, n) = Message.decode("\x09\x00\x00")
  doAssert uint8(m.kind) == 9 and n == 3 and m.kind == Kind(9) and $m.kind == "9"

# the decoded value does not share the input, and `=` copies
block:
  var input = x
  var (m, _) = Message.decode(input)
  input[3] = byte('j')
  doAssert m.body == bytesOf("hello")
  var m2 = m
  m2.body[0] = byte('j')
  doAssert m.body == bytesOf("hello")

# two files in one program: one BgnError
block:
  let (o, n) = Other.decode("\x00\x01x\x00\x00\x00\x01\x00\x00\x00\x02")
  doAssert n == 11 and o.c == [1'u32, 2] and o.encode().len == 11
  try:
    discard Other.decode("\x00\x05")
    doAssert false
  except BgnError as e:
    doAssert e.kind == bekShortInput and e.path == "Other.b"

# a format that holds itself is a ref: `=` shares it, bgnCopy does not
block:
  let (c, n) = Chain.decode("\xff\x07")
  doAssert n == 2 and c.next.value == 7
  var shared = c
  var copied = bgnCopy(c)
  shared.next.value = 8
  doAssert c.next.value == 8 and copied.next.value == 7

for size in 1 .. stream.len:
  var r = initReader()
  var got: seq[Message]
  var pos = 0
  while pos < stream.len:
    let n = min(size, stream.len - pos)
    got.add(r.feed(stream[pos ..< pos + n]))
    pos += n
  doAssert got == @[a, b, a]

block:
  var r = initReader()
  try:
    discard r.feed(bytesOf("\x02\x00\x05hello"))
    doAssert false
  except BgnError as e:
    doAssert e.kind == bekInvalid
  # a message that is not all there is kept
  var s = initReader()
  doAssert s.feed(@[1'u8, 255, 255]).len == 0
  # and is read when the rest comes
  doAssert s.feed(newSeq[byte](0xffff)).len == 1

echo "all passed"
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    text = DOC.read_text(encoding="utf-8")
    parts = {}
    for name in ("nim_bgn", "nim_example"):
        m = re.search(rf"<!-- {name} begin -->\s*```\w*\n(.*?)```\s*<!-- {name} end -->", text, re.S)
        if not m:
            print(f"no {name} in {DOC}")
            return 1
        parts[name] = m.group(1)
    work = pl.Path(tempfile.mkdtemp(prefix="nim_doc_"))
    try:
        (work / "frame.bgn").write_text(parts["nim_bgn"], encoding="utf-8")
        (work / "other.bgn").write_text(OTHER, encoding="utf-8")
        (work / "reader.nim").write_text(parts["nim_example"], encoding="utf-8")
        (work / "main.nim").write_text(MAIN, encoding="utf-8")
        for name, flags in (("frame", []), ("other", ["--runtime-module", "frame"])):
            sp.run([TOOLS / "ebmgen", "-i", work / f"{name}.bgn", "-o", work / f"{name}.ebm"], check=True, capture_output=True)
            sp.run([TOOLS / "ebm2nim", *flags, "-i", work / f"{name}.ebm", "-o", work / f"{name}.nim"], check=True, capture_output=True)
        for danger in ([], ["-d:danger"]):
            command = [NIM, "c", *danger, "--hints:off", "--warnings:off", "--nimcache:" + str(work / "cache"), "-o:main", "main.nim"]
            for c in (command, ["./main"]):
                r = sp.run(c, cwd=work, capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"{' '.join(map(str, c))} failed\n{(r.stdout + r.stderr)[-3000:]}")
                    return 1
            print(("-d:danger: " if danger else "") + r.stdout.strip())
            shutil.rmtree(work / "cache", ignore_errors=True)
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())
