#!/usr/bin/env python3
"""Checks a field with (input.peek = true) (ADR 0088) in every language.

This runs unictest with its own inputs and looks at the exit codes: 0 (decoded, and encoded into the
same bytes), 20 (decoded, and the encode failed) or 10 (the decode failed).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/peek_field/run.py [-l ebm2python,ebm2go:slice-io,...] [-j N] [-k TEXT] [--no-peek-check]

--no-peek-check runs the same inputs with the check of the encode left out (config.<lang>.no_peek_check).
"""

import argparse
import importlib.util
import pathlib as pl
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("subrange_offset_run", HERE.parent / "subrange_offset" / "run.py")
common = importlib.util.module_from_spec(spec)
spec.loader.exec_module(common)

SOURCE = common.WORK_DIR / "src" / "test" / "peek_field.bgn"
SAME, READ, FAIL = 0, 20, 10

# (name, format, input in hex, exit code)
CASES = [
    ("optional_there", "PeekOptional", "55 01 01 ff 04 02 a1 a2", SAME),
    ("optional_not_there", "PeekOptional", "55 04 02 a1 a2", SAME),
    ("optional_then_wrong", "PeekOptional", "55 01 01 ff 05 02 a1 a2", FAIL),
    ("optional_ends", "PeekOptional", "55", FAIL),
    ("two_first", "PeekTwoOptional", "01 01 ff 77", SAME),
    ("two_second", "PeekTwoOptional", "02 01 ff 77", SAME),
    ("two_none", "PeekTwoOptional", "77", SAME),
    ("two_ends", "PeekTwoOptional", "", FAIL),
    ("else_if", "PeekElse", "01 01 ff 77", SAME),
    ("else_elif", "PeekElse", "02 01 ff 77", SAME),
    ("else_error", "PeekElse", "03 01 ff 77", FAIL),
    ("else_else", "PeekElse", "04 77", SAME),
    ("match_a", "PeekMatch", "01 01 ff 77", SAME),
    ("match_b", "PeekMatch", "02 01 ff 77", SAME),
    ("match_error", "PeekMatch", "04 01 ff 77", FAIL),
    ("wide", "PeekWide", "8123 f1020384 810203 fffe", SAME),
    ("wide_short", "PeekWide", "8123 f10203", FAIL),
    ("head", "PeekHead", "8123 55", SAME),
    ("head_short", "PeekHead", "81", FAIL),
    ("fixed", "PeekFixed", "01 07", SAME),
    ("fixed_other", "PeekFixed", "01 08", FAIL),
    ("in_range", "PeekInRange", "02 01 07 55", SAME),
    # the byte after the range is not looked at
    ("in_range_short", "PeekInRange", "01 01 07 55", FAIL),
    ("items", "PeekItems", "02 55 01 01 ff 04 00 66 04 01 a1", SAME),
    ("branch", "PeekInBranch", "01 07", SAME),
    ("branch_other", "PeekInBranch", "02 07 08", SAME),
]
CHANGED_CASES = [
    ("changed", "PeekChanged", "05"),
    ("changed_head", "PeekChangedHead", "0005 77"),
    ("changed_after_optional", "PeekChangedOptional", "05"),
]
# the value that the field gets is the one that is written
CHANGED_TO_SAME = [
    ("changed_to_same", "PeekChanged", "09"),
    ("changed_head_to_same", "PeekChangedHead", "0009 77"),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(common.RUNNERS))
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("-k", default="", help="only the cases with this text in the name")
    parser.add_argument("--no-peek-check", action="store_true", help="leave the check of the encode out")
    args = parser.parse_args()
    cases = CASES + [(*c, SAME if args.no_peek_check else READ) for c in CHANGED_CASES] + [(*c, SAME) for c in CHANGED_TO_SAME]
    cases = [c for c in cases if args.k in c[0]]
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        dir = pl.Path(tmp)
        for runner in args.languages.split(","):
            source = SOURCE
            if args.no_peek_check:
                lang = runner.partition(":")[0].removeprefix("ebm2")
                source = dir / f"peek_field_{lang}.bgn"
                source.write_text(f"config.{lang}.no_peek_check = true\n" + SOURCE.read_text(encoding="utf-8"), encoding="utf-8")
            inputs = []
            for name, format, data, code in cases:
                path = dir / f"{name}.bin"
                path.write_bytes(bytes.fromhex(data))
                inputs.append({"name": name, "binary": str(path), "format_name": format, "source": str(source),
                               "failure_case": code == FAIL, "hex": False})
            result = common.run(runner, inputs, dir, args.jobs)
            codes = {r["input_name"]: r for r in result["results"]}
            wrong, shown = 0, set()
            for name, _, _, code in cases:
                got = codes.get(name)
                status = got and got["output_status"]
                if status != code:
                    wrong += 1
                    text = (got["output_stdout"] + got["output_stderr"]).strip()[-600:] if got else "not run: the generator failed"
                    print(f"{runner}: {name}: exit code {status}, not {code}")
                    if text not in shown:
                        shown.add(text)
                        print(text)
            failed |= wrong != 0
            print(f"{runner}: {len(cases) - wrong}/{len(cases)}", flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
