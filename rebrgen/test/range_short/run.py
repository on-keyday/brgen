#!/usr/bin/env python3
"""Can the caller tell an input that has not arrived yet from a wrong one (ADR 0074)?

Too few bytes at the end of the input are SHORT: more input can help. Too few bytes inside of a range
whose end is known are WRONG: no more input changes that, and a program that reads from a stream
would wait forever. Every language has its own way to say so, see KINDS; a language without a way
is not in the table yet.

This runs unictest with its own inputs and looks at the error that the decode gave.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/range_short/run.py [-l ebm2python,ebm2rust:std-io,...] [-j N] [-k TEXT]
"""

import argparse
import json
import os
import pathlib as pl
import re
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
OK, SHORT, WRONG = "ok", "short", "wrong"
# The range has not arrived as a whole, and what is in it does not fit: a decode that takes the range
# first sees the one, a decode that goes along the other.
EITHER = "short or wrong"

# (name, format, input in hex, what the decode says)
RANGE = [
    ("top_ok", "Top", "00010002", OK),
    ("top_cut", "Top", "000100", SHORT),
    ("sub_ok", "Sub", "04 00010002", OK),
    ("sub_cut", "Sub", "04 000100", SHORT),
    ("sub_small", "Sub", "03 000100", WRONG),
    ("sub_small_more", "Sub", "03 000100 02ff", WRONG),
    ("sub_small_cut", "Sub", "03 0001", EITHER),
    ("sub_left", "Sub", "05 0001000200", WRONG),
    ("dyn_ok", "Dyn", "04 03aabbcc", OK),
    ("dyn_cut", "Dyn", "04 03aabb", SHORT),
    ("dyn_wrong", "Dyn", "04 09aabbcc", WRONG),
    ("dyn_wrong_more", "Dyn", "04 09aabbcc ddeeff00112233", WRONG),
    ("list_ok", "List", "08 0001000200030004", OK),
    ("list_cut", "List", "08 00010002000300", SHORT),
    ("list_wrong", "List", "06 000100020003", WRONG),
    ("list_wrong_more", "List", "06 000100020003 ffff", WRONG),
    ("nest_ok", "Nest", "05 04 00010002", OK),
    ("nest_cut", "Nest", "05 04 000100", SHORT),
    ("nest_outer_small", "Nest", "04 04 000100", WRONG),
    ("nest_inner_small", "Nest", "04 03 000100 00", WRONG),
    ("nest_inner_small_more", "Nest", "04 03 000100 00ffff", WRONG),
    ("rest_ok", "Rest", "00 0001000200030004", OK),
    ("rest_empty", "Rest", "00", OK),
    ("rest_part", "Rest", "00 00010002000300", SHORT),
    ("tail_ok", "Tail", "00 00010002 0009", OK),
    ("tail_part", "Tail", "00 00010002 00", SHORT),
    ("tail_cut", "Tail", "00 00", SHORT),
    ("check_bad", "Check", "00 08", WRONG),
    ("check_cut", "Check", "00", SHORT),
    ("term_ok", "Term", "03 616200", OK),
    ("term_cut", "Term", "03 6162", SHORT),
    ("term_none", "Term", "03 616263", WRONG),
    ("term_none_more", "Term", "03 616263 00", WRONG),
]
FROM_BYTES = [
    ("from_ok", "From", "04 00010002", OK),
    ("from_cut", "From", "04 000100", SHORT),
    ("from_small", "From", "03 000100 ff", WRONG),
    ("from_tail_ok", "FromTail", "00 00010002", OK),
    ("from_tail_cut", "FromTail", "00 000100", SHORT),
    ("from_tail_trailer_ok", "FromTailTrailer", "00 00010002 0009", OK),
    ("from_tail_trailer_cut", "FromTailTrailer", "00 000100 0009", SHORT),
    ("from_tail_in_ok", "FromTailIn", "05 00 00010002", OK),
    ("from_tail_in_cut", "FromTailIn", "05 00 000100", SHORT),
    ("from_tail_in_small", "FromTailIn", "04 00 000100", WRONG),
]
AT_OFFSET = [
    ("at_ok", "At", "04 02 00010002", OK),
    ("at_cut", "At", "04 02 000100", SHORT),
    ("at_small", "At", "03 02 000100 ff", WRONG),
    ("at_rest_ok", "AtRest", "01 00010002", OK),
    ("at_rest_cut", "AtRest", "01 000100", SHORT),
    ("at_in_ok", "AtIn", "02 04 03 00010002", OK),
    ("at_in_cut", "AtIn", "02 04 03 000100", SHORT),
    ("at_in_small", "AtIn", "02 03 03 000100", WRONG),
    ("at_in_head_small", "AtIn", "01 04 03 00010002", WRONG),
    ("at_rest_far", "AtRest", "03 00", SHORT),
    ("at_rest_in_ok", "AtRestIn", "01 02 00010002", OK),
    ("at_rest_in_cut", "AtRestIn", "01 02 000100", SHORT),
    ("at_rest_in_empty", "AtRestIn", "01 02", SHORT),
    ("at_rest_in_far", "AtRestIn", "01 03", SHORT),
    # in the bytes of another field the offset counts from the first of them (ADR 0088), and no
    # input that comes later changes what is in them
    ("at_bytes_ok", "AtBytes", "06 04 02 00010002", OK),
    ("at_bytes_cut", "AtBytes", "06 04 02 000100", SHORT),
    ("at_bytes_wrong", "AtBytes", "05 04 02 000100 02ff", WRONG),
    ("at_bytes_small", "AtBytes", "05 03 02 000100 02ff", WRONG),
    ("at_rest_bytes_far", "AtRestBytes", "01 03 00010002", WRONG),
    ("at_rest_bytes_ok", "AtRestBytes", "05 01 00010002", OK),
    ("at_rest_bytes_wrong", "AtRestBytes", "04 01 000100 02ff", WRONG),
    ("at_to_end_bytes_ok", "AtToEnd", "01 00010002", OK),
    ("at_to_end_bytes_short", "AtToEnd", "01 000100", SHORT),
    ("at_to_end_bytes_in_range", "AtToEndIn", "04 01 000100 02ff", WRONG),
]
SOURCES = {"range.bgn": RANGE, "from_bytes.bgn": FROM_BYTES, "at_offset.bgn": AT_OFFSET}

# How the error says SHORT and how it says WRONG, in what the test program prints of it
RUST = (r"\bShortInput\(", r"\bInvalid\(")
KINDS = {
    "ebm2python": (r"\bBgnShortInput: ", r"\bBgnError: "),
    "ebm2ruby": (r"\bBgnShortInput: ", r"\bBgnFailure: "),
    "ebm2rust": RUST,
    "ebm2rattle": (r"EndOfInput\(", r"ArrayLengthMismatch\(|AssertError\("),
    "ebm2zig": (r"error\.EndOfStream", r"error\.ValidationFailed"),
    "ebm2go": (r"more input can help: true", r"more input can help: false"),
    "ebm2elixir": (r"^(Decode error: )?short_input: ", r"^(Decode error: )?invalid: "),
    "ebm2java": (r"^(Decode error: )?SHORT_INPUT: ", r"^(Decode error: )?INVALID: "),
    "ebm2swift": (r"^(Decode error: )?shortInput: ", r"^(Decode error: )?invalid: "),
    "ebm2kotlin": (r"^(Decode error: )?SHORT_INPUT: ", r"^(Decode error: )?INVALID: "),
    "ebm2scala": (r"^(Decode error: )?SHORT_INPUT: ", r"^(Decode error: )?INVALID: "),
    "ebm2csharp": (r"^(Decode error: )?SHORT_INPUT: ", r"^(Decode error: )?INVALID: "),
    "ebm2wuffs": (r"unexpected short read", r": validation failed"),
    "ebm2nim": (r"^(Decode error: )?bekShortInput: ", r"^(Decode error: )?bekInvalid: "),
    "ebm2odin": (r"^(Decode error: )?Short_Input: ", r"^(Decode error: )?Invalid: "),
    "ebm2d": (r"^(Decode error: )?shortInput: ", r"^(Decode error: )?invalid: "),
    "ebm2php": (r"^(Decode error: )?short_input: ", r"^(Decode error: )?invalid: "),
    "ebm2dart": (r"^(Decode error: )?shortInput: ", r"^(Decode error: )?invalid: "),
    "ebm2ts": (r"^(Decode error: )?short_input: ", r"^(Decode error: )?invalid: "),
    "ebm2julia": (r"^(Decode error: )?shortInput: ", r"^(Decode error: )?invalid: "),
    "ebm2ada": (r"^(Decode error: )?SHORT_INPUT: ", r"^(Decode error: )?INVALID: "),
    "ebm2cpp": (r"^(Decode failed: )?short_input: ", r"^(Decode failed: )?invalid: "),
    "ebm2lua": (r"^(Decode error: )?SHORT_INPUT: ", r"^(Decode error: )?INVALID: "),
}
NOT_SUPPORTED = {"ebm2wuffs": ("from_bytes.bgn", "at_offset.bgn")}
RUNNERS = [
    "ebm2python", "ebm2ruby", "ebm2zig", "ebm2elixir", "ebm2java", "ebm2kotlin", "ebm2scala", "ebm2csharp", "ebm2swift",
    "ebm2wuffs:default", "ebm2wuffs:chunked",
    "ebm2rust:std-io", "ebm2rust:zero-copy", "ebm2rust:async", "ebm2rust:async-zero-copy",
    "ebm2rattle", "ebm2go:std-io", "ebm2go:slice-io", "ebm2go:append-io", "ebm2go:bit-stream",
    "ebm2nim:default", "ebm2nim:danger", "ebm2d:default", "ebm2d:release", "ebm2php", "ebm2dart",
    "ebm2ts:typescript", "ebm2ts:javascript", "ebm2ts:typescript-bigint",
    "ebm2odin:default", "ebm2odin:speed", "ebm2julia:default", "ebm2julia:release", "ebm2ada", "ebm2cpp", "ebm2lua",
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
    # --clean-tmp empties the directory of every unictest that runs in the same place
    env = {**os.environ, "TMPDIR": str(dir), "TMP": str(dir), "TEMP": str(dir)}
    done = sp.run(cmd, cwd=WORK_DIR, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env)
    if not result.exists():
        sys.exit(f"{runner}: unictest gave no result\n{done.stdout[-2000:]}\n{done.stderr[-2000:]}")
    return {r["input_name"]: r for r in json.loads(result.read_text(encoding="utf-8"))["results"]}


def judge(runner: str, got: dict | None) -> tuple[str, str]:
    if not got:
        return "not run: the generator failed", ""
    # 20: the decode went through and the encode failed, as it does for a range at an offset
    if got["success"] or got["output_status"] == 20:
        return OK, ""
    output = got["output_stdout"] or ""
    error = re.search(r"UNICTEST_ERROR: decode:?(.*)", output)
    text = error.group(1).strip() if error else " ".join(output.split())[-300:]
    short, wrong = KINDS[runner.partition(":")[0]]
    if error and re.search(short, text):
        return SHORT, text
    if error and re.search(wrong, text):
        return WRONG, text
    return "another failure", text


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(RUNNERS))
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("-k", default="", help="only the cases with this text in the name")
    args = parser.parse_args()
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        dir = pl.Path(tmp)
        for runner in args.languages.split(","):
            inputs, expected = [], {}
            for source, cases in SOURCES.items():
                if source in NOT_SUPPORTED.get(runner.partition(":")[0], ()):
                    continue
                for name, format, data, says in cases:
                    if args.k not in name:
                        continue
                    path = dir / f"{name}.bin"
                    path.write_bytes(bytes.fromhex(data))
                    inputs.append({"name": name, "binary": str(path), "format_name": format,
                                   "source": f"$WORK_DIR/test/range_short/{source}", "failure_case": False, "hex": False})
                    expected[name] = says
            results = run(runner, inputs, dir, args.jobs)
            wrong = 0
            for name, says in expected.items():
                got, text = judge(runner, results.get(name))
                if got != says and not (says == EITHER and got in (SHORT, WRONG)):
                    wrong += 1
                    print(f"{runner}: {name}: {got}, not {says}: {text}")
            failed |= wrong != 0
            print(f"{runner}: {len(inputs) - wrong}/{len(inputs)}", flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
