#!/usr/bin/env python3
"""Checks the decode of a subrange with an offset (ADR 0061) in every language.

The encode of such a field always fails for now, so these inputs cannot be in test/inputs.json.
This runs unictest with its own inputs and looks at the exit codes: 20 (decoded, and the encode
failed) or 10 (the decode failed).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/subrange_offset/run.py [-l ebm2python,ebm2go:slice-io,...] [-j N] [-k TEXT]
"""

import argparse
import json
import os
import pathlib as pl
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = pl.Path(os.environ.get("SUBRANGE_OFFSET_WORK_DIR", HERE.parent.parent))
SOURCE = "$WORK_DIR/src/test/subrange_offset.bgn"
IN_BYTES = "$WORK_DIR/src/test/subrange_offset_bytes.bgn"
NTLM = "$WORK_DIR/../example/net_app/ntlm.bgn"
READ, FAIL = 20, 10

U64_MAX = "ff" * 8
# (name, format, input in hex, exit code)
CASES = [
    ("before", "OffsetAt", "00 02 00 02 55", READ),
    ("here", "OffsetAt", "02 02 a1 a2 55", READ),
    ("after", "OffsetAt", "05 02 a1 a2 55 a1 a2 66", READ),
    ("at_the_end", "OffsetAt", "05 02 a1 a2 55 a1 a2", READ),
    ("other_bytes", "OffsetAt", "05 02 a1 a2 55 a1 a3", FAIL),
    ("one_past_the_end", "OffsetAt", "06 02 a1 a2 55 a1 a2", FAIL),
    ("offset_past_the_end", "OffsetAt", "f0 02 a1 a2 55 a1 a2", FAIL),
    ("rest_in_it", "OffsetAt", "05 03 a1 a2 55 a1 a2 66", FAIL),
    ("too_short", "OffsetAt", "05 01 a1 a2 55 a1 a2 66", FAIL),
    ("wide", "OffsetWide", "0000000000000012 0000000000000002 a1 a2 a1 a2", READ),
    ("wide_offset_max", "OffsetWide", U64_MAX + " 0000000000000002 a1 a2 a1 a2", FAIL),
    ("wide_length_max", "OffsetWide", "0000000000000012" + U64_MAX + " a1 a2 a1 a2", FAIL),
    # 2^32 more: a 32 bit number would lose it
    ("wide_offset_2_32", "OffsetWide", "0000000100000012 0000000000000002 a1 a2 a1 a2", FAIL),
    ("wide_length_2_32", "OffsetWide", "0000000000000012 0000000100000002 a1 a2 a1 a2", FAIL),
    ("wide_sum_overflows", "OffsetWide", "fffffffffffffff0 0000000000000022 a1 a2 a1 a2", FAIL),
    ("signed", "OffsetSigned", "02 02 a1 a2", READ),
    ("negative_offset", "OffsetSigned", "ff 02 a1 a2", FAIL),
    ("negative_length", "OffsetSigned", "02 ff a1 a2", FAIL),
    ("cast", "OffsetCast", "02 02 a1 a2", READ),
    ("cast_negative_offset", "OffsetCast", "ff 02 a1 a2", FAIL),
    ("cast_negative_length", "OffsetCast", "02 ff a1 a2", FAIL),
    ("empty_at_the_end", "OffsetBytes", "03 00 55", READ),
    ("empty_past_the_end", "OffsetBytes", "04 00 55", FAIL),
    ("bytes_whole_input", "OffsetBytes", "00 04 55 66", READ),
    # the parent subrange is the bytes 1 to 5
    ("nested_inside", "OffsetNested", "05 03 02 a1 a2 55 b1 b2", READ),
    ("nested_before_parent", "OffsetNested", "05 00 02 05 00 55 b1 b2", READ),
    ("nested_after_parent", "OffsetNested", "05 06 02 b1 b2 55 b1 b2", READ),
    ("nested_past_the_end", "OffsetNested", "05 07 02 b1 b2 55 b1 b2", FAIL),
    # x is the bytes 3 to 6, and has a subrange at the offset 7
    ("offset_in_offset", "OffsetInOffset", "03 04 77 07 02 c1 c2 c1 c2", READ),
    ("offset_in_offset_before", "OffsetInOffset", "03 04 77 00 02 03 04 c1 c2", READ),
    ("offset_in_offset_wrong", "OffsetInOffset", "03 04 77 04 02 c1 c2 c1 c2", FAIL),
    ("to_end", "OffsetToEnd", "0a 0000000000000002 a1 a1 b1 b2", READ),
    ("to_end_before", "OffsetToEnd", "00 000000000000000c 00 a1 b1 b2", READ),
    ("to_end_past_the_end", "OffsetToEnd", "0e 0000000000000000 a1 a1 b1 b2", FAIL),
    ("items", "OffsetItems", "06 04 02 a1 a2 55 b1 b2 a1 a2", READ),
    ("items_rest", "OffsetItems", "06 04 01 b1 b2 55 b1 b2 a1 a2", FAIL),
    ("position", "OffsetPos", "09 0000000000000001 0000000000000009", READ),
    ("position_other", "OffsetPos", "09 0000000000000001 0000000000000000", FAIL),
    ("position_after_other", "OffsetPos", "09 0000000000000009 0000000000000009", FAIL),
]
# the offset counts from the first of the bytes that the field is read from (ADR 0088)
IN_BYTES_CASES = [
    ("bytes_forward", "DataOffset", "ff 07 05 02 a1 b1 00 a1 b1 77", READ),
    ("bytes_own", "DataOffset", "ff 04 02 02 a1 b1 77", READ),
    # the place that the offset names when it counts from the start of the whole input
    ("bytes_not_outside", "DataOffset", "ff 04 04 02 a1 b1 77", FAIL),
    ("bytes_past_the_end", "DataOffset", "ff 05 04 02 a1 b1 a1 b1", FAIL),
    ("bytes_then_outside", "DataOffsetThenOutside", "04 02 02 a1 b1 03 a1 b1", READ),
    ("bytes_then_outside_wrong", "DataOffsetThenOutside", "04 02 02 a1 b1 02 a1 b1", FAIL),
    ("bytes_nested", "DataOffsetNested", "08 ee 06 04 02 a1 b1 a1 b1 77", READ),
    ("bytes_nested_wrong", "DataOffsetNested", "08 ee 06 06 02 a1 b1 a1 b1 77", FAIL),
    # from the start of the bytes and not of the range in them
    ("bytes_range", "DataOffsetRange", "06 ee 04 04 02 a1 b1 77", READ),
    ("bytes_range_wrong", "DataOffsetRange", "06 ee 04 02 02 a1 b1 77", FAIL),
]
# MS-NLMP: the messages of 4.2.2.3, 4.2.3.3 and 4.2.4.3; the last one with the two parts of the
# payload in the other order and gaps between them; and with a name that ends after the input
NTLM_CASES = [
    ("challenge_4223", READ),
    ("challenge_4233", READ),
    ("challenge_4243", READ),
    ("challenge_reordered", READ),
    ("challenge_name_past_end", FAIL),
]

RUNNERS = [
    "ebm2python", "ebm2go:std-io", "ebm2go:slice-io", "ebm2go:append-io", "ebm2go:bit-stream",
    "ebm2ts:typescript", "ebm2ts:javascript", "ebm2ts:typescript-bigint",
    "ebm2rust:std-io", "ebm2rust:zero-copy", "ebm2rust:async", "ebm2rust:async-zero-copy",
    "ebm2ada", "ebm2cpp", "ebm2java", "ebm2c", "ebm2zig", "ebm2llvm", "ebm2hike",
    "ebm2csharp", "ebm2scala", "ebm2kotlin", "ebm2dart", "ebm2elixir", "ebm2swift", "ebm2php", "ebm2lua", "ebm2ruby",
    "ebm2ocaml", "ebm2nim", "ebm2rmw", "ebm2d", "ebm2odin", "ebm2julia", "ebm2systemverilog",
]


def run(runner: str, inputs: list, dir: pl.Path, jobs: int) -> dict:
    name, _, option = runner.partition(":")
    config = dir / "unictest.json"
    config.write_text(json.dumps({
        "runners": [{"file": f"$WORK_DIR/{path.relative_to(WORK_DIR).as_posix()}"}
                    for path in sorted(WORK_DIR.glob(f"src/*/{name}/unictest_runner.json"))],
        "inputs": inputs,
    }))
    result = dir / "result.json"
    result.unlink(missing_ok=True)
    unictest = os.environ.get("UNICTEST", str(WORK_DIR.parent / "tool" / "unictest"))
    cmd = [unictest, "-c", str(config), "--clean-tmp", "--shorter-path", "--parallel-limit", str(jobs),
           "--output-json", str(result), "--target-runner", name]
    if option:
        cmd += ["--target-option-set", option]
    done = sp.run(cmd, cwd=WORK_DIR, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if not result.exists():
        sys.exit(f"{runner}: unictest gave no result\n{done.stdout[-2000:]}\n{done.stderr[-2000:]}")
    return json.loads(result.read_text(encoding="utf-8"))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(RUNNERS))
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("-k", default="", help="only the cases with this text in the name")
    args = parser.parse_args()
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        dir = pl.Path(tmp)
        inputs, expected = [], {}
        for source, (name, format, data, code) in [(SOURCE, c) for c in CASES] + [(IN_BYTES, c) for c in IN_BYTES_CASES]:
            path = dir / f"{name}.bin"
            path.write_bytes(bytes.fromhex(data))
            inputs.append({"name": name, "binary": str(path), "format_name": format, "source": source,
                           "failure_case": code == FAIL, "hex": False})
            expected[name] = code
        for name, code in NTLM_CASES:
            inputs.append({"name": name, "binary": f"$WORK_DIR/test/binary_data/ntlm/{name}.dat",
                           "format_name": "NtlmChallengeMessage", "source": NTLM,
                           "failure_case": code == FAIL, "hex": True})
            expected[name] = code
        inputs = [i for i in inputs if args.k in i["name"]]
        for runner in args.languages.split(","):
            result = run(runner, inputs, dir, args.jobs)
            codes = {r["input_name"]: r for r in result["results"]}
            wrong = 0
            shown = set()
            for i in inputs:
                got = codes.get(i["name"])
                code = got and got["output_status"]
                if code != expected[i["name"]]:
                    wrong += 1
                    text = (got["output_stdout"] + got["output_stderr"]).strip()[-600:] if got else "not run: the generator failed"
                    print(f"{runner}: {i['name']}: exit code {code}, not {expected[i['name']]}")
                    if text not in shown:
                        shown.add(text)
                        print(text)
            failed |= wrong != 0
            print(f"{runner}: {len(inputs) - wrong}/{len(inputs)}", flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
