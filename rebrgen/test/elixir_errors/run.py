#!/usr/bin/env python3
"""Checks the kind and the text of the errors of ebm2elixir (ADR 0074): {:error, kind, message}.

The cases are those of go_errors that Elixir has (its output grows, so there is no short output),
and an input that ends in each of the fields that one pattern reads.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/elixir_errors/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
SOURCES = {"Dns": "../example/dns.bgn", "WebSocket": "../example/websocket.bgn", "Probe": "test/elixir_errors/probe.bgn"}

# (an expression, the kind, the message[, the offset and the bytes needed; nil if not given])
CASES = [
    ("Dns.PureLabel.decode(<<5, ?a>>)", "short_input", "PureLabel.data: input ends: 5 bytes needed, 1 left", 1, 4),
    ("Dns.PureLabel.decode(<<70, 0::560>>)", "invalid", "PureLabel.length: check failed: length <= 63"),
    ("Dns.PureLabel.encode(%{Dns.PureLabel.new() | length: 70, data: <<0::560>>})", "value", "PureLabel.length: check failed: length <= 63"),
    ("Dns.DNSLabel.decode(<<0x40>>)", "invalid", "DNSLabel.decode: unexpected label"),
    ("Dns.DNSLabel.encode(%{Dns.DNSLabel.new() | prefix: 5})", "value", "DNSLabel.prefix: does not fit in 2 bits"),
    ("Dns.DNSLabel.encode(%{Dns.DNSLabel.new() | prefix: 3})", "value", "DNSLabel: the union holds another case than its condition chooses"),
    ("WebSocket.Frame.decode(<<9, 0>>)", "invalid", "Frame.FIN: check failed: FIN == 1"),
    # one pattern reads a, b, c and the bit group x..y
    ("Probe.Fields.decode(<<>>)", "short_input", "Fields.a: input ends: 1 byte needed, 0 left", 0, 1),
    ("Probe.Fields.decode(<<1, 2>>)", "short_input", "Fields.b: input ends: 2 bytes needed, 1 left", 1, 1),
    ("Probe.Fields.decode(<<1, 2, 3, 4, 5, 6>>)", "short_input", "Fields.c: input ends: 4 bytes needed, 3 left", 3, 1),
    ("Probe.Fields.decode(<<1, 2, 3, 4, 5, 6, 7>>)", "short_input", "Fields.x..y: input ends: 1 byte needed, 0 left", 7, 1),
    # the range is not there yet; it is there and too short for Pair
    ("Probe.Range.decode(<<4, 0, 1, 0>>)", "short_input", "Range.p: input ends: the range needs 4 bytes, 3 left", 1, 1),
    ("Probe.Range.decode(<<3, 0, 1, 0>>)", "invalid", "Pair.r: input ends: 2 bytes needed, 1 left", 3, None),
    # the path of a field without a name is its format
    ("Probe.Magic.decode(<<?a>>)", "short_input", "Magic: input ends: 2 bytes needed, 1 left", 0, 1),
    ("Probe.Magic.decode(<<\"ac\", 1>>)", "invalid", "Magic: Assertion failed"),
    ("Probe.Magic.decode(<<\"ab\", 5>>)", "invalid", "Magic.n: check failed: n <= LIMIT"),
    # the offset is from the start of the input: after a range, in a range in a range, at an offset
    ("Probe.Ranges.decode(<<5, 2, 9, 9, 1, 2, 0, 0>>)", "short_input", "Ranges.end: input ends: 4 bytes needed, 2 left", 6, 2),
    ("Probe.Ranges.decode(<<5, 1, 9, 9, 1, 2, 0, 0, 0, 0, 3, 0>>)", "invalid", "Inner.x: input ends: 2 bytes needed, 1 left", 2, None),
    ("Probe.Ranges.decode(<<5, 2, 9, 9, 1, 2, 0, 0, 0, 9, 7, 7>>)", "short_input", "Ranges.far: subrange out of the input: 2 bytes at offset 11, but the input has 12", 11, 1),
    ("Probe.Ranges.decode(<<5, 2, 9, 9, 1, 2, 0, 0, 0, 3, 7, 7>>)", "ok", ""),
    ("Probe.Ranges.encode(%{Probe.Ranges.new() | n: 300})", "value", "Ranges.n: does not fit in 8 bits"),
    # an end of the whole input stays a short input inside of a range of a known length, also in front of the offset
    ("Probe.Far.decode(<<1, 2, 0>>)", "short_input", "Inner.x: input ends: 2 bytes needed, 1 left", 2, 1),
    ("Probe.Far.decode(<<1, 4, 0>>)", "short_input", "FarIn.x: subrange out of the input: 0 bytes at offset 4, but the input has 3", 4, 1),
    # bytes taken up to the end go on with the input, in a range with the range
    ("Probe.Rest.decode(<<0>>)", "short_input", "Inner.x: input ends: 2 bytes needed, 1 left", None, 1),
    ("Probe.RestIn.decode(<<1, 0>>)", "invalid", "Inner.x: input ends: 2 bytes needed, 1 left", None, None),
    # the fields after an array up to the end; of a count, the elements are the least that is missing
    ("Probe.Tail.decode(<<1>>)", "short_input", "Tail.body: Input is too short for the fields after the array", 0, 1),
    ("Probe.Tail.decode(<<1, 2>>)", "ok", ""),
    ("Probe.TailCount.decode(<<3::64>>)", "short_input", "TailCount.body: Input is too short for the fields after the array", 8, 1),
    ("Probe.TailCount.decode(<<3::64, 1, 2, 3, 4>>)", "short_input", "TailCount.body: Input is too short for the fields after the array", 8, 2),
    ("Probe.TailCount.decode(<<-1::64, 1>>)", "short_input", "TailCount.body: Input is too short for the fields after the array", 8, 2**64 - 1),
    ("Probe.TailCount.decode(<<3::64, 1, 2, 3, 4, 5, 6, 7>>)", "ok", ""),
    ("Probe.TailRun.decode(<<7, 0>>)", "short_input", "TailRun.body: Input is too short for the fields after the array", 0, 1),
    ("Probe.TailRun.decode(<<7, 0, 7>>)", "ok", ""),
    ("Probe.TailRange.decode(<<1, 7, 7>>)", "invalid", "Tail.body: Input is too short for the fields after the array", 1, None),
    # a struct that is not there: in a field, in a field of it, in an array, in an arm
    ("Probe.Nested.encode(%Probe.Nested{})", "value", "Nested.deep: the value is not set"),
    ("Probe.Nested.encode(%{Probe.Nested.new() | head: nil})", "value", "Nested.head: the value is not set"),
    ("Probe.Nested.encode(%{Probe.Nested.new() | deep: %Probe.Deep{}})", "value", "Deep.inner: the value is not set"),
    ("Probe.Nested.encode(%{Probe.Nested.new() | list: [Probe.Inner.new(), nil]})", "value", "Nested.list: the value is not set"),
    ("Probe.Nested.encode(Probe.Nested.set_part(%{Probe.Nested.new() | head: %Probe.Inner{x: 2}}, nil))", "value", "Nested.part: the value is not set"),
    ("Probe.Nested.encode(Probe.Nested.new())", "ok", ""),
    ("raised.(fn -> Probe.Nested.set_body(%Probe.Nested{}, \"a\") end)", "value", "Nested.deep: the value is not set"),
    ("raised.(fn -> Probe.Nested.total(%Probe.Nested{head: %Probe.Inner{}}) end)", "value", "Nested.deep: the value is not set"),
    ("if(Probe.Nested.body(%Probe.Nested{}) == nil, do: :ok)", "ok", ""),
    ("Probe.U1f385u30b5u30f3u30bf.decode(<<1, 2, 3, 4>>)", "ok", ""),
    ("Probe.U1f385u30b5u30f3u30bf.decode(<<1, 2, 5, 4>>)", "invalid", "🎅サンタ.decode: check failed: 合計() != 9"),
]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="elixir_errors_"))
    fails = 0
    try:
        for name, source in SOURCES.items():
            sp.run([WORK_DIR / "tool" / "ebmgen", "-i", WORK_DIR / source, "-o", work / "a.ebm"], check=True, capture_output=True)
            (work / f"{name}.ex").write_bytes(sp.run([WORK_DIR / "tool" / "ebm2elixir", "-i", work / "a.ebm", "--module-name", name], check=True, capture_output=True).stdout)
        lines = ["show = fn", "  {:error, e} -> IO.puts(\"CASE #{e.kind} #{inspect(e.offset)} #{inspect(e.needed)} #{e.message}\")", "  _ -> IO.puts(\"CASE ok\")", "end"]
        lines += ["raised = fn f -> try do f.() rescue e in Probe.Error -> {:error, e} end end"]
        (work / "main.exs").write_text("\n".join(lines + [f"show.({e})" for e, *_ in CASES]) + "\n")
        sp.run(["elixirc", "--warnings-as-errors", *[f"{name}.ex" for name in SOURCES]], check=True, cwd=work)
        r = sp.run(["elixir", "main.exs"], cwd=work, capture_output=True, text=True)
        got = [line[5:] for line in r.stdout.splitlines() if line.startswith("CASE ")]
        for i, (expression, kind, message, *place) in enumerate(CASES):
            offset, needed = ["nil" if v is None else v for v in place or (None, None)]
            want = "ok" if kind == "ok" else f"{kind} {offset} {needed} {message}"
            line = got[i] if i < len(got) else "(nothing)"
            ok = line == want
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{expression}: {line}" + ("" if ok else f"   want: {want}"))
        if fails:
            print(r.stderr[-2000:])
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print(f"failed: {fails}" if fails else "all passed")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
