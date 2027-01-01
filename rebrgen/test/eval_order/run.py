#!/usr/bin/env python3
"""Checks the order in which the parts of an expression are evaluated.

Each format of order.bgn has a field that gives the result of an expression. Calls in the expression
change a field that the expression reads, too. The formats are decoded and encoded again: the encoded
bytes must be the input. The main programs are those of array_copy.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/eval_order/run.py [-l c,ada,...] [-j N] [--tool-dir DIR] [--keep]
"""

import argparse
import concurrent.futures
import importlib.util
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
spec = importlib.util.spec_from_file_location("array_copy", HERE.parent / "array_copy" / "run.py")
array_copy = importlib.util.module_from_spec(spec)
spec.loader.exec_module(array_copy)

INPUTS = {
    "Operands": [1, 23], "TwoCalls": [1, 23], "ShortCircuit": [1, 0, 35], "OneOfTwo": [1, 0, 221],
    "Index": [1, 5, 6, 7, 8, 69], "IndexInIndex": [1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 6], "Arguments": [1, 45],
    "Compared": [1, 3], "Repeated": [1, 35], "Elif": [1, 0, 9], "Matched": [1, 22], "MatchedInBranch": [1, 0, 32], "OtherFormat": [1, 23],
    "ObjectOfCall": [1, 3, 4, 5, 42], "Store": [1, 1, 1, 1, 1, 65], "OneSide": [1, 0, 77],
    "StoreResult": [1, 250], "CallOnElement": [1, 4, 5, 6, 71],
    "StoreArray": [1, 2, 12],
}
NOT_FOR_C = {"StoreArray"}
NOT_FOR_C_LINE = "# Not for C:"


def run(names, formats, args):
    """the names of what failed"""
    if not names:
        return []
    array_copy.INPUTS = {fmt: INPUTS[fmt] for fmt in formats}
    array_copy.large_array.FORMATS = formats
    work = pl.Path(tempfile.mkdtemp(prefix="eval_order_"))
    failed = []
    try:
        source = (HERE / "order.bgn").read_text()
        if names == ["c"]:
            source = source[:source.index(NOT_FOR_C_LINE)]
        (work / "order.bgn").write_text(source)
        sp.run([args.tool_dir / "ebmgen", "-i", work / "order.bgn", "-o", work / "p.ebm"], check=True)
        for fmt in formats:
            (work / fmt).write_bytes(bytes(INPUTS[fmt]))
        harnesses = {name: array_copy.HARNESSES[name]() for name in names}
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for name, results in zip(names, pool.map(lambda n: array_copy.run_language(n, work, args.tool_dir, harnesses[n], False), names)):
                if isinstance(results, str):
                    print(f"{name}: {results}")
                    failed.append(name)
                    continue
                wrong = {fmt: text for fmt, text in results.items() if text}
                print(f"{name:7} {len(results) - len(wrong)}/{len(results)}", flush=True)
                for fmt, text in wrong.items():
                    print(f"    {fmt}: {text}")
                    failed.append(f"{name} {fmt}")
    finally:
        print(f"work directory: {work}") if args.keep else shutil.rmtree(work)
    return failed


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(array_copy.HARNESSES))
    parser.add_argument("-j", "--jobs", type=int, default=3)
    parser.add_argument("--tool-dir", type=lambda p: pl.Path(p).resolve(), default=WORK_DIR / "tool")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(args.tool_dir), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    array_copy.FAILING_LANGUAGES = ()
    array_copy.c_errors = lambda dir, work: ""  # of the formats of array_copy
    names = args.languages.split(",")
    failed = run([n for n in names if n != "c"], list(INPUTS), args)
    if "c" in names:
        failed += run(["c"], [fmt for fmt in INPUTS if fmt not in NOT_FOR_C], args)
    print("failed: " + ", ".join(failed) if failed else "all passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
