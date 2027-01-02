#!/usr/bin/env python3
"""Checks what a decode function made with --trace tells.

1. The calls for the formats of probe.bgn are those of expected.txt (also with --use-bigint and --javascript).
2. With --all, for every input of test/inputs.json: the result of decode is the same as without --trace, the
   calls are nested, and the positions are in the input.

Usage (from rebrgen/, after the tools are built into tool/; needs node 22.18 or later):

    python test/trace/run.py [--all] [--tool-dir DIR] [--update]
"""

import argparse
import concurrent.futures
import json
import os
import pathlib as pl
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
MAX_SIZE = 32768  # a larger array of bytes that is read one by one takes ebm2ts too long
INPUTS = [("T", "0112345678"), ("T", "02123456"), ("T", "011234567"),
          ("Mixed", "01a10001000200000005616263010203010299"), ("Mixed", "02a1000100021234616263010203010299"),
          ("Bits", "1234512345"), ("Little", "341212"), ("Dynamic", "013412"), ("Dynamic", "001234"),
          ("Text", "414200ff"), ("Units", "000100026162ff"), ("Whole", "00aabbccdd"), ("FromBytes", "0212340077"),
          ("Own", "058101"), ("Table", "0102030405060708090a0b0c")]


def node(*args, input=None):
    return sp.run(["node", "--no-warnings", HERE / "calls.mjs", *args], input=input, capture_output=True, text=True, timeout=120)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--all", action="store_true")
    parser.add_argument("--tool-dir", type=lambda p: pl.Path(p).resolve(), default=WORK_DIR / "tool")
    parser.add_argument("--update", action="store_true", help="write expected.txt")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(args.tool_dir), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    failed = False
    with tempfile.TemporaryDirectory() as temporary:
        work = pl.Path(temporary)

        def generate(source, name, *options):
            """None, or why a file could not be made"""
            ebm = work / f"{name}.ebm"
            if not ebm.exists():
                r = sp.run([args.tool_dir / "ebmgen", "-i", source, "-o", ebm], capture_output=True, text=True)
                if r.returncode != 0:
                    return None, r.stderr
            out = work / (name + "".join(options) + (".mjs" if "--javascript" in options else ".ts"))
            r = sp.run([args.tool_dir / "ebm2ts", *options, "-i", ebm, "-o", out], capture_output=True, text=True)
            return (out, "") if r.returncode == 0 else (None, r.stderr)

        expected = HERE / "expected.txt"
        for options in [["--trace"], ["--trace", "--use-bigint"], ["--trace", "--javascript"]]:
            module, error = generate(HERE / "probe.bgn", "probe", *options)
            if module is None:
                sys.exit(error)
            got = "".join(f"== {format} {data}\n{node('show', module, format, data).stdout}" for format, data in INPUTS)
            if args.update:
                expected.write_text(got)
                args.update = False
            same = got == expected.read_text()
            failed |= not same
            print(f"probe {' '.join(options)}: {'PASS' if same else 'FAIL'}")
            if not same:
                for a, b in zip(expected.read_text().splitlines(), got.splitlines()):
                    if a != b:
                        print(f"  expected {a}\n  got      {b}")
                        break

        if args.all:
            inputs = {}
            for i in json.loads((WORK_DIR / "test/inputs.json").read_text()):
                inputs.setdefault(i["source"], []).append(i)

            def check(source, name):
                path = source.replace("$WORK_DIR", str(WORK_DIR))
                plain, error = generate(path, name)
                if plain is None:
                    return [f"skipped {source}: {error.strip().splitlines()[0][:150]}"]
                traced, error = generate(path, name, "--trace")
                if traced is None:
                    return [f"FAIL {source}: {error.strip().splitlines()[0][:200]}"]
                lines, names, results = [], [], []
                for i in inputs[source]:
                    data = pl.Path(i["binary"].replace("$WORK_DIR", str(WORK_DIR))).read_bytes()
                    if i.get("hex"):
                        data = bytes.fromhex("".join("".join(line.split("#")[0].split()) for line in data.decode().splitlines()))
                    if len(data) > MAX_SIZE:
                        results.append(f"skipped {i['name']}: {len(data)} bytes")
                        continue
                    lines.append(f"{i['format_name']} {data.hex()}\n")
                    names.append(i["name"])
                r = node("same", traced, plain, input="".join(lines))
                got = r.stdout.splitlines()
                if len(got) != len(names):
                    return results + [f"FAIL {source}: {r.stderr[-300:]}"]
                return results + [f"{line}\t{name}" for line, name in zip(got, names)]

            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                lines = [line for result in pool.map(check, inputs, [f"f{n}" for n in range(len(inputs))]) for line in result]
            for line in lines:
                if not line.startswith("ok"):
                    print(line)
            bad = sum(line.startswith("FAIL") for line in lines)
            failed |= bad > 0
            print(f"inputs: {sum(line.startswith('ok') for line in lines)} PASS, {bad} FAIL, {sum(line.startswith('skipped') for line in lines)} skipped")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
