#!/usr/bin/env python3
"""Checks the error of ebm2lua of a failed decode or encode (ADR 0074): a table with kind ("SHORT_INPUT"
where more input may help, "INVALID" where the data are wrong, "VALUE" where a value does not fit in an
encode, "UNSUPPORTED" for a form that the generated code cannot do yet), path, what, offset and needed,
whose tostring is "<path>: <what>" (and " (at offset N)" where the offset is known).

Also that the text has the names of the .bgn and none of the generated code (tmp12).

The formats and the inputs are those of exception_errors (test/exception_errors/probe.bgn), as in
zig_errors.

Usage (from rebrgen/, after the tools are built into tool/; lua5.4 or lua is in PATH):

    python test/lua_errors/run.py [--keep]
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
PROBE = WORK_DIR / "test/exception_errors/probe.bgn"
SHORT = "SHORT_INPUT"
WRONG = "INVALID"
VALUE = "VALUE"

# (format, input in hex, the kind of the error or OK)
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
]

# (format, input in hex that decodes, a change of the decoded value (Lua, of `x`), the kind of the error of the encode or OK)
ENCODE = [
    ("Range", "04 00010002", "", "OK"),
    # fewer / more bytes than the length of the range: the value does not fit
    ("Range", "04 00010002", "x.n = 5", VALUE),
    ("Range", "04 00010002", "x.n = 3", VALUE),
    # a range at an offset cannot be written yet
    ("Ranges", "050209090102000000030707", "", "UNSUPPORTED"),
]

MAIN = """local g = dofile("probe.lua")

local function hex(s)
    return (s:gsub("%x%x", function(c) return string.char(tonumber(c, 16)) end))
end

local function say(ok, e)
    if ok then
        print("CASE OK")
    elseif getmetatable(e) == nil or type(e) ~= "table" then
        print("CASE not a table: " .. tostring(e))
    else
        print(string.format("CASE %s needed=%d offset=%s | %s", e.kind, e.needed, tostring(e.offset), tostring(e)))
    end
end

local function show(format, data)
    say(pcall(g[format].decode, hex(data)))
end

local function encode(format, data, change)
    local ok, x = pcall(g[format].decode, hex(data))
    if not ok then
        print("CASE decode " .. tostring(x))
        return
    end
    change(x)
    say(pcall(x.encode, x))
end
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    lua = shutil.which("lua5.4") or shutil.which("lua") or os.environ.get("LUA")
    if not lua:
        sys.exit("no lua5.4 or lua in PATH")
    work = pl.Path(tempfile.mkdtemp(prefix="lua_errors_"))
    fails = 0
    try:
        # without the names that are not ASCII: from the comment before them up to the next format
        text = PROBE.read_text(encoding="utf-8")
        source = work / "probe.bgn"
        source.write_text(text[:text.index("# names that are not ASCII")] + text[text.index("format Inner:"):], encoding="utf-8")
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", source, "-o", work / "probe.ebm"], check=True, capture_output=True)
        out = sp.run([WORK_DIR / "tool" / "ebm2lua", "-i", work / "probe.ebm"], check=True, capture_output=True).stdout
        (work / "probe.lua").write_bytes(out)
        calls = [f'show("{format}", "{data.replace(" ", "")}")' for format, data, _ in DECODE]
        calls += [f'encode("{format}", "{data.replace(" ", "")}", function(x) {change} end)' for format, data, change, _ in ENCODE]
        (work / "main.lua").write_text(MAIN + "\n".join(calls) + "\n", encoding="utf-8")
        r = sp.run([lua, "main.lua"], cwd=work, capture_output=True, text=True)
        got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
        cases = [(f"{format} {data}", want) for format, data, want in DECODE]
        cases += [(f"encode {format} {data} {change}".rstrip(), want) for format, data, change, want in ENCODE]
        for i, (name, want) in enumerate(cases):
            line = got[i] if i < len(got) else "(nothing)"
            problems = []
            if want == "OK":
                if line != "OK":
                    problems.append("want OK")
            else:
                m = re.match(r"(\w+) needed=(\d+) offset=(\S+) \| (.*)", line)
                if not m:
                    problems.append(f"want {want}")
                else:
                    kind, needed, offset, text = m.groups()
                    if kind != want:
                        problems.append(f"want {want}")
                    # the text has the names of the .bgn, and none of the generated code
                    if re.search(r"\btmp\d|bgn_", text):
                        problems.append("a name of the generated code in the text")
                    if kind == SHORT and needed == "0" and "ends" in text and "range" not in text:
                        problems.append("no bytes needed")
            ok = not problems
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{name}: {line}" + ("" if ok else "   " + "; ".join(problems)))
        if r.returncode != 0:
            print(r.stderr[-3000:])
            fails += 1
    finally:
        if args.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    print(f"{'FAIL' if fails else 'PASS'}: {fails} failed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
