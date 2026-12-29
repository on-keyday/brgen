#!/usr/bin/env python3
"""Checks that `a = b` copies an array and a format, in every language.

Each format of probe.bgn copies a value, changes one of the two, and checks the other. The formats
are decoded and encoded again: the encoded bytes must be the input, except for Input, which stores a 9
into a field: the encode gives the 9, and the bytes that were given to decode must still be the old ones.
The code of read_only.bgn, where nothing is changed after it is assigned, may have no copy in it.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/array_copy/run.py [-l ts,java,...] [-j N] [--tool-dir DIR] [--keep]
"""

import argparse
import concurrent.futures
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
sys.path.insert(0, str(HERE.parent / "large_array"))
import run as large_array  # noqa: E402  (the main program and the build of each language)

INPUTS = {
    "LocalStore": [1, 2, 1], "LocalAppend": [2, 1, 2, 2, 7], "SourceStore": [1, 2, 1], "SourceInCall": [1, 2, 1],
    "TwoAppends": [2, 1, 2, 4], "InLoop": [1, 2, 3], "Numbers": [0, 1, 0, 2, 0, 1], "Assigned": [1, 2, 5, 6, 1],
    "FieldToField": [1, 2, 5, 6, 1], "LocalToField": [1, 2, 5, 6, 1], "Whole": [1, 2, 3, 1], "StructArray": [1, 2, 3, 2],
    "ArrayOfStruct": [1, 2, 3, 4, 5, 6, 1], "Element": [1, 2, 3, 4, 5, 6, 1], "Appended": [1, 4, 5, 6, 1, 2, 3, 1],
    "Returned": [2, 1, 2, 1], "Parameter": [2, 1, 2, 2], "ParameterStore": [2, 1, 2, 1], "ParameterOfField": [2, 1, 2, 1],
    "VectorInFormat": [2, 1, 2, 1], "Branch": [1, 1, 2, 1], "Recursive": [1, 5, 0, 6, 5], "State": [2, 1, 2, 1],
    "RecursiveInner": [5, 1, 6, 0, 6], "VectorInVector": [1, 2, 3, 4, 3], "ArrayInArray": [2, 1, 2, 3, 4, 1], "ParameterNumber": [1, 3], "IntoItself": [5, 1, 6, 0, 16], "Conditional": [1, 1, 2, 3, 4, 1],
    "KeptAndChanged": [2, 1, 2, 1, 2, 1, 1, 1], "Input": [2, 1, 2, 1],
}
# failing.bgn: only these languages have functions that can fail (ADR 0057)
FAILING = {"Failing": [2, 1, 2, 1, 2, 1, 1, 1]}
FAILING_LANGUAGES = ("go", "python")

# what a copy looks like in the code; elixir has none, because no value of it ever changes
COPY = {
    "ts": r"brgen_copy|= new Uint8Array\((this|r|p|q)\b|\[\.\.\.", "java": r"bgnCopy|\.clone\(\)", "scala": r"bgnCopy|\.clone\(\)",
    "csharp": r"BgnCopy", "dart": r"_bgnCopy|= Uint8List\.fromList\((this|r|p|q)\b", "kotlin": r"bgnCopy|= \w+(\.\w+)*\.copyOf\(\)",
    "lua": r"(?<!function )_bgn\.(copy|clone)\(", "python": r"_bgn_copy|(=|return) bytearray\((self|r|p|q)\b", "ruby": r"_bgn_copy|\.dup\b",
    "php": r"unserialize", "swift": r"bgnCopy", "go": r"brgenCopy|\[:0:0\]", "hike": r"ebmCopy", "elixir": None,
    "ocaml": r"Bgn\.copy",
}


def inputs_of(name):
    return {**INPUTS, **FAILING} if name in FAILING_LANGUAGES else INPUTS


def run_language(name, work, tool_dir, harness):
    """{format: "" or what is wrong}, or one text if the code does not compile"""
    source, files, build, command = harness
    ebm = "failing.ebm" if name in FAILING_LANGUAGES else "p.ebm"
    dir = work / name
    dir.mkdir()
    flags = {"go": ["--package=main"], "elixir": ["--module-name", "Probe"]}.get(name, [])
    generated = sp.run([tool_dir / f"ebm2{name}", *flags, "-i", work / ebm], capture_output=True)
    if generated.returncode != 0:
        return "no code: " + generated.stderr.decode()[-2000:]
    (dir / source).write_bytes(generated.stdout)
    read_only = sp.run([tool_dir / f"ebm2{name}", *flags, "-i", work / "read_only.ebm"], check=True, capture_output=True).stdout.decode()
    if COPY[name] and not re.search(COPY[name], generated.stdout.decode()):
        return "the pattern of a copy is not in the code"
    if found := [line.strip() for line in read_only.splitlines() if COPY[name] and re.search(COPY[name], line)]:
        return "copies what nothing changes: " + "; ".join(found)
    for file, text in files.items():
        (dir / file).write_text(text)
    for step in build:
        r = sp.run(step, cwd=dir, capture_output=True, text=True)
        if r.returncode != 0:
            return f"{' '.join(step)} failed\n{(r.stdout + r.stderr)[-3000:]}"
    results = {}
    for fmt in inputs_of(name):
        try:
            r = sp.run([*command, fmt, work / fmt], cwd=dir, capture_output=True, text=True, timeout=60)
        except sp.TimeoutExpired:
            results[fmt] = "does not end"
            continue
        # the main program compares what encode gives with the bytes that it gave to decode
        answer = r.stdout.split()[-1] if r.returncode == 0 and r.stdout.split() else "failed"
        expected = "DIFFERENT" if fmt == "Input" else "ok"
        if answer != expected:
            results[fmt] = "the input was changed" if fmt == "Input" and answer == "ok" else (answer + " " + r.stderr[-300:].strip().replace("\n", " ")).strip()
        else:
            results[fmt] = ""
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(large_array.LANGUAGES))
    parser.add_argument("-j", "--jobs", type=int, default=3)
    parser.add_argument("--tool-dir", type=lambda p: pl.Path(p).resolve(), default=WORK_DIR / "tool")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(args.tool_dir), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="array_copy_"))
    failed = []
    try:
        (work / "failing.bgn").write_text((HERE / "probe.bgn").read_text() + "\n" + (HERE / "failing.bgn").read_text())
        for source, ebm in ((HERE / "probe.bgn", "p.ebm"), (HERE / "read_only.bgn", "read_only.ebm"), (work / "failing.bgn", "failing.ebm")):
            sp.run([args.tool_dir / "ebmgen", "-i", source, "-o", work / ebm], check=True, capture_output=True)
        for fmt, data in {**INPUTS, **FAILING}.items():
            (work / fmt).write_bytes(bytes(data))
        names = args.languages.split(",")
        harnesses = {}
        for name in names:
            large_array.FORMATS = list(inputs_of(name))
            harnesses[name] = large_array.LANGUAGES[name]()
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for name, results in zip(names, pool.map(lambda n: run_language(n, work, args.tool_dir, harnesses[n]), names)):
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
    print("failed: " + ", ".join(failed) if failed else "all passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
