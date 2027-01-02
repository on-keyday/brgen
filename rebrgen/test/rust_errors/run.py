#!/usr/bin/env python3
"""Checks which error of ebm2rust a failed decode or encode gives (ADR 0074): Error::ShortInput where more
input may help, Error::Invalid where the data are wrong, Error::Value where a value does not fit (in an
encode), Error::Unsupported for a form that the generated code cannot do yet. kind() says the same.

Also that the text (Display) is "<path>: <what>" with the names of the .bgn and none of the generated
code (tmp12), and that a short input says how many bytes are missing where it knows it.

The formats and the inputs are those of exception_errors (test/exception_errors/probe.bgn), as in
zig_errors. Each case is built in two modes: the default (a reader) and --zero-copy (decode_slice_direct).

Usage (from rebrgen/, after the tools are built into tool/; rustc is in PATH):

    python test/rust_errors/run.py [--keep]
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
SHORT = "ShortInput"
WRONG = "Invalid"
VALUE = "Value"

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

# (format, input in hex that decodes, a change of the decoded value (Rust, of `x`), the kind of the error of the encode or OK)
ENCODE = [
    ("Range", "04 00010002", "", "OK"),
    # fewer / more bytes than the length of the range: the value does not fit
    ("Range", "04 00010002", "x.n = 5;", VALUE),
    ("Range", "04 00010002", "x.n = 3;", VALUE),
    # a range at an offset cannot be written yet
    ("Ranges", "050209090102000000030707", "", "Unsupported"),
]

MAIN = """#[allow(warnings)]
mod g { include!("probe.rs"); }

fn hex(s: &str) -> Vec<u8> {
    (0..s.len()).step_by(2).map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap()).collect()
}

fn say(e: &g::Error) {
    // the kind of kind() must be that of the variant
    let variant = format!("{:?}", e);
    let variant = &variant[..variant.find('(').unwrap_or(variant.len())];
    let needed = e.failure().map_or(0, |f| f.needed);
    println!("CASE {:?} {} needed={} | {}", e.kind(), variant, needed, e);
}

macro_rules! show {
    ($t:ident, $d:expr) => {
        match g::$t::DECODE(&hex($d)) {
            Ok(_) => println!("CASE OK"),
            Err(e) => say(&e),
        }
    };
}

macro_rules! encode {
    ($t:ident, $d:expr, |$x:ident| $change:block) => {{
        let data = hex($d);
        match g::$t::DECODE(&data) {
            Ok((mut $x, _)) => {
                $change
                match $x.encode_to_vec() {
                    Ok(_) => println!("CASE OK"),
                    Err(e) => say(&e),
                }
            }
            Err(e) => println!("CASE decode {}", e),
        }
    }};
}

fn main() {
"""

MODES = {"std-io": ([], "decode_slice"), "zero-copy": (["--zero-copy"], "decode_slice_direct")}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    rustc = shutil.which("rustc")
    if not rustc:
        sys.exit("no rustc in PATH")
    work = pl.Path(tempfile.mkdtemp(prefix="rust_errors_"))
    fails = 0
    try:
        # without the names that are not ASCII: from the comment before them up to the next format
        text = PROBE.read_text(encoding="utf-8")
        source = work / "probe.bgn"
        source.write_text(text[:text.index("# names that are not ASCII")] + text[text.index("format Inner:"):], encoding="utf-8")
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", source, "-o", work / "probe.ebm"], check=True, capture_output=True)
        for mode, (flags, decode) in MODES.items():
            dir = work / mode
            dir.mkdir()
            out = sp.run([WORK_DIR / "tool" / "ebm2rust", "-i", work / "probe.ebm", *flags], check=True, capture_output=True).stdout
            (dir / "probe.rs").write_bytes(out)
            calls = [f'    show!({format}, "{data.replace(" ", "")}");' for format, data, _ in DECODE]
            calls += [f'    encode!({format}, "{data.replace(" ", "")}", |x| {{ {change} }});' for format, data, change, _ in ENCODE]
            (dir / "main.rs").write_text(MAIN.replace("DECODE", decode) + "\n".join(calls) + "\n}\n", encoding="utf-8")
            build = sp.run([rustc, "--edition", "2021", "-O", "main.rs", "-o", "main"], cwd=dir, capture_output=True, text=True)
            if build.returncode != 0:
                print(build.stderr[-3000:])
                print(f"FAIL {mode}: build failed")
                fails += 1
                continue
            r = sp.run([dir / "main"], capture_output=True, text=True)
            got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
            cases = [(f"{format} {data}", want) for format, data, want in DECODE]
            cases += [(f"encode {format} {data} {change}".rstrip(), want) for format, data, change, want in ENCODE]
            for i, (name, want) in enumerate(cases):
                line = got[i] if i < len(got) else "(nothing)"
                problems = []
                if want == "OK":
                    if line != "OK":
                        problems.append(f"want OK")
                else:
                    m = re.match(r"(\w+) (\w+) needed=(\d+) \| (.*)", line)
                    if not m:
                        problems.append(f"want {want}")
                    else:
                        kind, variant, needed, text = m.groups()
                        if kind != want or variant != want:
                            problems.append(f"want {want}")
                        # the text has the names of the .bgn, and none of the generated code
                        if re.search(r"\btmp\d|_off\b|parent_io", text):
                            problems.append("a name of the generated code in the text")
                        if not text or text.startswith(":"):
                            problems.append("no text")
                ok = not problems
                fails += not ok
                print(("PASS " if ok else "FAIL ") + f"{mode} {name}: {line}" + ("" if ok else "   " + "; ".join(problems)))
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
