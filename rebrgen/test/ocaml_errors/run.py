#!/usr/bin/env python3
"""Checks the errors of ebm2ocaml (ADR 0074, ADR 0077).

1. The kind, the text, the offset and the bytes needed of the errors: the cases of elixir_errors.
2. Only the value of the error comes out of the public decode and encode: random inputs to every
   public decode of the files, and the values that they give to encode, raise no exception
   (Invalid_argument, Out_of_memory, Not_found, Division_by_zero, Stack_overflow, Bgn.Failed ...).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/ocaml_errors/run.py [--keep] [--count N]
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
SOURCES = {"dns": "../example/dns.bgn", "websocket": "../example/websocket.bgn", "probe": "test/elixir_errors/probe.bgn"}
# more formats for the random inputs only
RANDOM_SOURCES = {"arp": "../example/arp.bgn", "bson": "../example/bson.bgn", "cbor": "../example/cbor.bgn", "bgp": "../example/bgp.bgn", "png": "../example/png.bgn", "lz4_frame": "../example/archive/lz4_frame.bgn"}

# (an expression that gives a result, the kind, the message[, the offset and the bytes needed])
# an offset that is not known is -1, the bytes needed that are not known are 0
CASES = [
    ('Dns.PureLabel.decode "\\005a"', "short_input", "PureLabel.data: input ends: 5 bytes needed, 1 left", 1, 4),
    ('Dns.PureLabel.decode ("\\070" ^ String.make 70 \'\\000\')', "invalid", "PureLabel.length: check failed: length <= 63"),
    ("Dns.PureLabel.encode { (Dns.PureLabel.create ()) with length = 70; data = Bytes.make 70 '\\000' }", "value", "PureLabel.length: check failed: length <= 63"),
    ('Dns.DNSLabel.decode "\\x40"', "invalid", "DNSLabel.decode: unexpected label"),
    ("Dns.DNSLabel.encode { (Dns.DNSLabel.create ()) with prefix = 5 }", "value", "DNSLabel.prefix: does not fit in 2 bits"),
    ("Dns.DNSLabel.encode { (Dns.DNSLabel.create ()) with prefix = 3 }", "value", "DNSLabel: the union holds another case than its condition chooses"),
    ('Websocket.Frame.decode "\\009\\000"', "invalid", "Frame.FIN: check failed: FIN == 1"),
    # one pattern reads a, b, c and the bit group x..y
    ('Probe.Fields.decode ""', "short_input", "Fields.a: input ends: 1 byte needed, 0 left", 0, 1),
    ('Probe.Fields.decode "\\001\\002"', "short_input", "Fields.b: input ends: 2 bytes needed, 1 left", 1, 1),
    ('Probe.Fields.decode "\\001\\002\\003\\004\\005\\006"', "short_input", "Fields.c: input ends: 4 bytes needed, 3 left", 3, 1),
    ('Probe.Fields.decode "\\001\\002\\003\\004\\005\\006\\007"', "short_input", "Fields.x..y: input ends: 1 byte needed, 0 left", 7, 1),
    # the range is not there yet; it is there and too short for Pair
    ('Probe.Range.decode "\\004\\000\\001\\000"', "short_input", "Range.p: input ends: the range needs 4 bytes, 3 left", 1, 1),
    ('Probe.Range.decode "\\003\\000\\001\\000"', "invalid", "Pair.r: input ends: 2 bytes needed, 1 left", 3, None),
    # the path of a field without a name is its format
    ('Probe.Magic.decode "a"', "short_input", "Magic: input ends: 2 bytes needed, 1 left", 0, 1),
    ('Probe.Magic.decode "ac\\001"', "invalid", "Magic: Assertion failed"),
    ('Probe.Magic.decode "ab\\005"', "invalid", "Magic.n: check failed: n <= LIMIT"),
    # the offset is from the start of the input: after a range, in a range in a range, at an offset
    ('Probe.Ranges.decode "\\005\\002\\009\\009\\001\\002\\000\\000"', "short_input", "Ranges.end: input ends: 4 bytes needed, 2 left", 6, 2),
    ('Probe.Ranges.decode "\\005\\001\\009\\009\\001\\002\\000\\000\\000\\000\\003\\000"', "invalid", "Inner.x: input ends: 2 bytes needed, 1 left", 2, None),
    ('Probe.Ranges.decode "\\005\\002\\009\\009\\001\\002\\000\\000\\000\\009\\007\\007"', "short_input", "Ranges.far: subrange out of the input: 2 bytes at offset 11, but the input has 12", 11, 1),
    ('Probe.Ranges.decode "\\005\\002\\009\\009\\001\\002\\000\\000\\000\\003\\007\\007"', "ok", ""),
    ("Probe.Ranges.encode { (Probe.Ranges.create ()) with n = 300 }", "value", "Ranges.n: does not fit in 8 bits"),
    # the fields after an array up to the end; of a count, the elements are the least that is missing
    ('Probe.Tail.decode "\\001"', "short_input", "Tail.body: Input is too short for the fields after the array", 0, 1),
    ('Probe.Tail.decode "\\001\\002"', "ok", ""),
    ('Probe.TailCount.decode "\\000\\000\\000\\000\\000\\000\\000\\003"', "short_input", "TailCount.body: Input is too short for the fields after the array", 8, 1),
    ('Probe.TailCount.decode "\\000\\000\\000\\000\\000\\000\\000\\003\\001\\002\\003\\004"', "short_input", "TailCount.body: Input is too short for the fields after the array", 8, 2),
    # 2^64 - 1 elements: more bytes than an int holds, so the largest int
    ('Probe.TailCount.decode "\\255\\255\\255\\255\\255\\255\\255\\255\\001"', "short_input", "TailCount.body: Input is too short for the fields after the array", 8, "max_int"),
    ('Probe.TailCount.decode "\\000\\000\\000\\000\\000\\000\\000\\003\\001\\002\\003\\004\\005\\006\\007"', "ok", ""),
    ('Probe.TailRun.decode "\\007\\000"', "short_input", "TailRun.body: Input is too short for the fields after the array", 0, 1),
    ('Probe.TailRun.decode "\\007\\000\\007"', "ok", ""),
    ('Probe.TailRange.decode "\\001\\007\\007"', "invalid", "Tail.body: Input is too short for the fields after the array", 1, None),
    ('Probe.Uf0u9fu8eu85ue3u82ub5ue3u83ub3ue3u82ubf.decode "\\001\\002\\003\\004"', "ok", ""),
    ('Probe.Uf0u9fu8eu85ue3u82ub5ue3u83ub3ue3u82ubf.decode "\\001\\002\\005\\004"', "invalid", "🎅サンタ.decode: check failed: 合計() != 9"),
    # a position out of the input
    ('Dns.PureLabel.decode ~pos:3 "\\000"', "invalid", "the position 3 is not in the input", 3, None),
]

SHOW = """
let kind_text = function
  | `Short_input -> "short_input" | `Invalid -> "invalid" | `Value -> "value"
  | `Short_output -> "short_output" | `Unsupported -> "unsupported"
let show_case kind offset needed message =
  let needed = if needed = max_int then "max_int" else string_of_int needed in
  Printf.printf "CASE %s %d %s %s\\n" (kind_text kind) offset needed message
"""


def public_decoders(ml: str) -> list[str]:
    """the public modules of a generated file that have a decode"""
    names = []
    current = None
    for line in ml.splitlines():
        m = re.match(r"module (\w+) = struct$", line)
        if m:
            current = m.group(1)
        elif current and line.startswith("    let decode ?(pos = 0)"):
            names.append(current)
    return names


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--count", type=int, default=3000, help="random inputs for each format")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="ocaml_errors_"))
    fails = 0
    try:
        files = {}
        for name, source in {**SOURCES, **RANDOM_SOURCES}.items():
            sp.run([WORK_DIR / "tool" / "ebmgen", "-i", WORK_DIR / source, "-o", work / "a.ebm"], check=True, capture_output=True)
            ml = sp.run([WORK_DIR / "tool" / "ebm2ocaml", "-i", work / "a.ebm"], check=True, capture_output=True).stdout
            (work / f"{name}.ml").write_bytes(ml)
            files[name] = public_decoders(ml.decode())
        lines = [SHOW]
        for unit in files:
            m = unit.capitalize()
            lines.append(f"let show_{unit} = function Ok _ -> print_endline \"CASE ok\" | Error (e : {m}.Bgn.error) -> show_case e.kind e.offset e.needed e.message")
        for expression, *_ in CASES:
            unit = expression.split(".")[0].lstrip("(").lower()
            lines.append(f"let () = show_{unit} ({expression})")
        # random inputs: decode, and encode what it gives; any exception that comes out is a failure
        lines.append("let escaped = ref 0")
        lines.append("let () = Random.init 20270101")
        lines.append(f"let inputs = List.init {args.count} (fun i -> String.init (if i < 64 then i else Random.int 96) (fun _ -> Char.chr (if Random.int 4 = 0 then 255 else Random.int 256)))")
        for unit, modules in files.items():
            for mod in modules:
                path = f"{unit.capitalize()}.{mod}"
                lines.append(
                    f"let () = List.iter (fun s -> match {path}.decode s with"
                    f" | Ok (v, _) -> (match {path}.encode v with _ -> () | exception e -> incr escaped; Printf.printf \"ESCAPE {path}.encode %s %S\\n\" (Printexc.to_string e) s)"
                    f" | Error _ -> () | exception e -> incr escaped; Printf.printf \"ESCAPE {path}.decode %s %S\\n\" (Printexc.to_string e) s) inputs"
                )
        lines.append('let () = Printf.printf "ESCAPED %d\\n" !escaped')
        (work / "main.ml").write_text("\n".join(lines) + "\n")
        units = [f"{name}.ml" for name in files]
        # the generated files with all the warnings as errors; the test itself without them
        for command in (["ocamlfind", "ocamlopt", "-w", "+a-4-9-40-41-42-44-45-70", "-warn-error", "+a", "-c", *units],
                        ["ocamlfind", "ocamlopt", "-w", "-a", "-c", "main.ml"],
                        ["ocamlfind", "ocamlopt", *[u.replace(".ml", ".cmx") for u in units], "main.cmx", "-o", "main"]):
            r = sp.run(command, cwd=work, capture_output=True, text=True)
            if r.returncode:
                print(r.stdout[-3000:], r.stderr[-3000:])
                return 1
        r = sp.run(["./main"], cwd=work, capture_output=True, text=True, timeout=600)
        got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
        for i, (expression, kind, message, *place) in enumerate(CASES):
            offset, needed = place or (None, None)
            offset = -1 if offset is None else offset
            needed = 0 if needed is None else needed
            want = "ok" if kind == "ok" else f"{kind} {offset} {needed} {message}"
            line = got[i] if i < len(got) else "(nothing)"
            ok = line == want
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{expression}: {line}" + ("" if ok else f"   want: {want}"))
        escapes = [line for line in r.stdout.splitlines() if line.startswith("ESCAPE ")]
        for line in escapes[:20]:
            print("FAIL " + line)
        fails += len(escapes)
        count = sum(len(m) for m in files.values())
        print(f"random inputs: {count} decoders x {args.count} inputs, {len(escapes)} exceptions came out")
        if r.returncode or not any(line.startswith("ESCAPED ") for line in r.stdout.splitlines()):
            fails += 1
            print(f"main ended with {r.returncode}: {r.stderr[-2000:]}")
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print(f"failed: {fails}" if fails else "all passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
