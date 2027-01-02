#!/usr/bin/env python3
"""Checks the kind, the offset, the missing bytes and the text of the errors of ebm2ts (ADR 0074).

The formats and the inputs are those of exception_errors (test/exception_errors/probe.bgn). Each .bgn is
its own module with its own BgnError; main imports them all, and tells an error by its name. It runs
the TypeScript (node strips the types) and the JavaScript (--javascript) of each. It also checks that
the error of another module is not instanceof the class of this one, that a RangeError of the user
passes as it is, and that an encode whose output is too short says short_output.

Usage (from rebrgen/, after the tools are built into tool/; node 22.18 or newer is in PATH):

    python test/ts_errors/run.py [--keep]
"""

import argparse
import json
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
SOURCES = {"dns": "../example/dns.bgn", "websocket": "../example/websocket.bgn", "probe": "test/exception_errors/probe.bgn"}
# the module of a format
MODULE = {"PureLabel": "dns", "DNSLabel": "dns", "Frame": "websocket"}

# (format, input in hex, the kind, the offset, the bytes needed, the message without the offset[, the
# offset of the io])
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
    # a length above what a number holds exactly: the check is after the read of it
    ("Huge", "ffffffffffffffff00", "unsupported", 0, 0, "integer 18446744073709551615 is out of the range a number represents exactly; generate with --use-bigint to handle it"),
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
    # an io with an offset: it counts from the start of the view
    ("Fields", "ffff 0102", "short_input", 3, 1, "Fields.b: input ends: 2 bytes needed, 1 left", 2),
]
# (format, the value, the bytes of the output, the kind, the needed bytes, the message)
ENCODE = [
    ("PureLabel", "{length: 70, data: new Uint8Array(70)}", 100, "value", 0, "PureLabel.length: check failed: length <= 63"),
    ("PureLabel", "{length: 3, data: new Uint8Array(2)}", 100, "value", 0, "PureLabel.data: 2 elements, but the length is 3"),
    ("DNSLabel", "{prefix: 5}", 100, "value", 0, "DNSLabel.prefix: does not fit in 2 bits"),
    ("DNSLabel", "{prefix: 3}", 100, "value", 0, "DNSLabel: the union holds another case than its condition chooses"),
    # a range has room for its length only: more is a value that does not fit it
    ("Range", "{n: 3, p: {l: 0, r: 0}}", 100, "value", 0, "Pair.r: output ends: 2 bytes needed, 1 left"),
    ("Range", "{n: 5, p: {l: 0, r: 0}}", 100, "value", 0, "Range.p: subrange length mismatch: expected 5, got 4"),
    # the output is too short
    ("PureLabel", "{length: 3, data: new Uint8Array(3)}", 2, "short_output", 2, "PureLabel.data: output ends: 3 bytes needed, 1 left"),
    ("Range", "{n: 4, p: {l: 0, r: 0}}", 3, "short_output", 2, "Range.p: output ends: 4 bytes needed, 2 left"),
]

MAIN = """import * as dns from "./dns.EXT";
import * as websocket from "./websocket.EXT";
import * as probe from "./probe.EXT";

function hex(s) {
    const r = new Uint8Array(s.length / 2);
    for (let i = 0; i < r.length; i++) {
        r[i] = parseInt(s.substring(i * 2, i * 2 + 2), 16);
    }
    return r;
}

function show(f) {
    let r = "OK -1 0 ";
    try {
        f();
    } catch (e) {
        if (e instanceof Error && e.name === "BgnError") {
            r = `${e.kind} ${e.offset} ${e.needed} ${e.message}`;
            if (e.path !== "" && !e.message.startsWith(e.path + ": ")) {
                r += ` / the path ${e.path} is not the start`;
            }
            if (String(e) !== `BgnError: ${e.message}`) {
                r += ` / String(e) is ${String(e)}`;
            }
        } else {
            r = `another error: ${e && e.constructor ? e.constructor.name : typeof e}: ${e && e.message}`;
        }
    }
    console.log(`CASE ${r}`);
}

function io(data, offset) {
    return { view: new DataView(data.buffer, data.byteOffset, data.byteLength), offset: offset };
}

function out(n) {
    return { view: new DataView(new ArrayBuffer(n)), offset: 0 };
}
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    node = shutil.which("node")
    if not node:
        sys.exit("no node in PATH")
    cases = []
    calls = []
    # the name in the code of each format (a letter that is not ASCII is u<hex>, ADR 0044): ebm2ts lists
    # them in its test info, read below
    names = {}
    named = lambda mod, format: names.get(mod, {}).get(format, format)
    for format, data, kind, offset, needed, message, *at in DECODE:
        at = at[0] if at else 0
        mod = MODULE.get(format, "probe")
        cases.append((f"{format} {data}", f"{kind} {offset} {needed} " + (message + (f" (at offset {offset})" if offset >= 0 else "") if message else "")))
        calls.append(lambda mod=mod, format=format, data=data, at=at: f'show(() => {mod}.{named(mod, format)}_decode(io(hex("{data.replace(" ", "")}"), {at})));')
    for format, value, size, kind, needed, message in ENCODE:
        mod = MODULE.get(format, "probe")
        cases.append((f"{format} {value} into {size} bytes", f"{kind} -1 {needed} {message}"))
        calls.append(lambda mod=mod, format=format, value=value, size=size: f"show(() => {mod}.{named(mod, format)}_encode(out({size}), {value}));")
    # a field from the bytes of another is written into a room that grows
    cases.append(("Body decode and encode", "OK -1 0 "))
    calls.append('show(() => { const x = probe.Body_decode(io(hex("aa05040102030405"), 0)); const w = out(8); probe.Body_encode(w, x);'
                 ' if (w.offset !== 7 || hex("aa050401020304").some((b, i) => b !== new Uint8Array(w.view.buffer)[i])) throw new Error("not the same bytes"); });')
    cases.append(("the error of another module", "OK -1 0 "))
    calls.append('show(() => { try { dns.PureLabel_decode(io(hex("05"), 0)); } catch (e) {'
                 ' if (!(e instanceof dns.BgnError) || e instanceof probe.BgnError || e.kind !== probe.BgnErrorKind.SHORT_INPUT) throw new Error("instanceof"); } });')
    cases.append(("a BgnError of the user", "unspecified -1 0 mine"))
    calls.append('show(() => { throw new probe.BgnError(probe.BgnErrorKind.UNSPECIFIED, "", "mine"); });')
    cases.append(("a RangeError of the user", "another error: RangeError: mine"))
    calls.append('show(() => { throw new RangeError("mine"); });')
    fails = 0
    work = pl.Path(tempfile.mkdtemp(prefix="ts_errors_"))
    try:
        for name, source in SOURCES.items():
            sp.run([WORK_DIR / "tool" / "ebmgen", "-i", WORK_DIR / source, "-o", work / f"{name}.ebm"], check=True, capture_output=True)
        for ext, flags in (("ts", []), ("js", ["--javascript"])):
            for name in SOURCES:
                info = work / f"{name}.{ext}.info.json"
                out = sp.run([WORK_DIR / "tool" / "ebm2ts", "-i", work / f"{name}.ebm", "--test-info", info, *flags], check=True, capture_output=True).stdout
                (work / f"{name}.{ext}").write_bytes(out)
                names[name] = json.loads(info.read_text(encoding="utf-8")).get("type_names", {})
            main_file = work / f"main_{ext}.mjs"
            main_file.write_text(MAIN.replace("EXT", ext) + "\n".join(call() if callable(call) else call for call in calls) + "\n", encoding="utf-8")
            r = sp.run([node, main_file], cwd=work, capture_output=True, text=True, encoding="utf-8")
            got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
            for i, (case, want) in enumerate(cases):
                line = got[i] if i < len(got) else "(nothing)"
                ok = line == want
                fails += not ok
                print(("PASS " if ok else "FAIL ") + f"{ext} {case}: {line}" + ("" if ok else f"   want: {want}"))
            if fails or r.returncode != 0:
                print(r.stderr[-3000:])
                fails += r.returncode != 0
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print(f"failed: {fails}" if fails else "all passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
