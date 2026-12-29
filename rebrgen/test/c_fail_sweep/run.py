#!/usr/bin/env python3
"""What the C code frees when an allocation fails, for a few inputs of unictest.

unictest runs the C test of each input with EBM_C_FAIL_SWEEP=1: before the test, the input is
decoded and encoded again and again, each time with the n-th allocation (append, allocate,
reserve, grow) failing, and freed. LeakSanitizer and ASan then find what a failed decode or
encode does not free, or frees twice. Each input is run twice: without DecoderInput.reserve
(append grows each vector) and with it (EBM_C_DECODER_RESERVE=1: a vector of a known length is
made at once, and a reserve that fails grows the vector half of the way first).

INPUTS are inputs where such a leak was found once: input.map, an element of a vector decoded
into a temporary, nested and recursive formats, a format with its own codec.

Usage (from rebrgen/, after the tools are built into tool/ and ../tool/unictest):

    python test/c_fail_sweep/run.py [--all] [--parallel-limit N]

--all sweeps every input of unictest (about 13 minutes on 4 cores for each of the two runs).
By hand, the same as --all for one run is:

    EBM_C_FAIL_SWEEP=1 python script/unictest.py --target-runner ebm2c --parallel-limit 4 --output-json save/sweep.json > save/sweep.log 2>&1
"""

import argparse
import json
import os
import pathlib as pl
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent

INPUTS = [
    "input_map_hello_masked",  # input.map into a local vector
    "websocket_masked_ping",  # input.map in a format with a union
    "dns_packet_multi",  # vectors of formats that own vectors
    "http_chunked",  # an element read into a variable, then appended
    "avro_array_two_blocks",  # elements appended block by block
    "bgp_update_test",  # nested formats in vectors
    "thrift_compact_struct",  # nested and recursive
    "msgpack_values",  # recursive values
    "recursive_vector_tree",  # a recursive format through a pointer
    "own_codec_recursive_nested",  # a format with its own codec
]

RUNS = [
    ("append", {}),
    ("reserve", {"EBM_C_DECODER_RESERVE": "1"}),
]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--all", action="store_true", help="every input of unictest, not INPUTS")
    parser.add_argument("--parallel-limit", default="4")
    args = parser.parse_args()
    ok = True
    with tempfile.TemporaryDirectory(prefix="c_fail_sweep_") as tmp:
        for name, env in RUNS:
            out = pl.Path(tmp) / f"{name}.json"
            log = pl.Path(tmp) / f"{name}.log"
            cmd = [sys.executable, "script/unictest.py", "--target-runner", "ebm2c", "--print-stdout", "--parallel-limit", args.parallel_limit, "--output-json", str(out)]
            if not args.all:
                for i in INPUTS:
                    cmd += ["--target-input", i]
            with open(log, "w") as f:
                sp.run(cmd, cwd=WORK_DIR, stdout=f, stderr=sp.STDOUT, env=dict(os.environ, EBM_C_FAIL_SWEEP="1", **env))
            if not out.exists():
                print(f"{name}: no results")
                print(log.read_text(errors="replace")[-4000:])
                ok = False
                continue
            results = json.loads(out.read_text())["results"]
            failed = [f"{r['input_name']}/{r.get('format_name', '')}" for r in results if not r.get("success")]
            print(f"{name}: {len(results) - len(failed)}/{len(results)} passed")
            if not args.all and len({r["input_name"] for r in results}) != len(INPUTS):
                print(f"{name}: {len(INPUTS)} inputs, results of {sorted({r['input_name'] for r in results})}")
                ok = False
            for f_ in failed:
                print(f"  FAIL {f_}")
                ok = False
            if failed:
                found = [line for line in log.read_text(errors="replace").splitlines() if "Sanitizer" in line or "SUMMARY" in line]
                print("\n".join(found[:20]))
    print("all passed" if ok else "failed")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
