#!/usr/bin/env python3
"""Splits a merged test_results.json into what the page of the results can load.

The output of the tests is most of the file (hundreds of MB), more than a browser can hold
as one string. This writes, beside each other:

    results_index.json   every test without its output. The strings that repeat are in
                         `strings`; a row has the values in the order of `fields`, and
                         `output` is [chunk, position], or null for a test without output
    outputs/<n>.json.gz  [[stdout, stderr], ...] of the tests of chunk n

script/unictest_result.html reads the index, and a chunk when a test is opened.

Usage:
    python script/split_unictest_results.py test_results.json <output directory>
"""

import argparse
import gzip
import json
import pathlib

INTERNED = ["runner", "option_set", "source", "format_name", "input_name", "status_interpretation", "error_message"]
PLAIN = ["success", "failure_case", "output_status"]
CHUNK = 2_000_000  # characters of output in a chunk, before gzip


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("results", type=pathlib.Path)
    ap.add_argument("out", type=pathlib.Path)
    args = ap.parse_args()
    data = json.loads(args.results.read_text(encoding="utf-8"))
    outputs = args.out / "outputs"
    outputs.mkdir(parents=True, exist_ok=True)

    strings, numbers, rows = [], {}, []
    chunk, size, chunks = [], 0, 0

    def intern(text):
        if text is None:
            return None
        if text not in numbers:
            numbers[text] = len(strings)
            strings.append(text)
        return numbers[text]

    def flush():
        nonlocal chunk, size, chunks
        if chunk:
            text = json.dumps(chunk, ensure_ascii=False, separators=(",", ":"))
            (outputs / f"{chunks}.json.gz").write_bytes(gzip.compress(text.encode("utf-8", "surrogatepass"), 6, mtime=0))
            chunks, chunk, size = chunks + 1, [], 0

    known = {*INTERNED, *PLAIN, "output_stdout", "output_stderr"}
    for r in data["results"]:
        if unknown := r.keys() - known:
            raise SystemExit(f"a field that the index does not have: {sorted(unknown)}")
        pair = [r.get("output_stdout") or "", r.get("output_stderr") or ""]
        where = None
        if any(pair):
            where = [chunks, len(chunk)]
            chunk.append(pair)
            size += len(pair[0]) + len(pair[1])
        rows.append([intern(r.get(f)) for f in INTERNED] + [r.get(f) for f in PLAIN] + [where])
        if size >= CHUNK:
            flush()
    flush()

    index = {k: v for k, v in data.items() if k != "results"}
    index |= {"interned": len(INTERNED), "fields": [*INTERNED, *PLAIN, "output"], "strings": strings, "rows": rows}
    text = json.dumps(index, ensure_ascii=False, separators=(",", ":"))
    (args.out / "results_index.json").write_text(text, encoding="utf-8", errors="surrogatepass")
    print(f"{len(rows)} tests: index {len(text) / 1e6:.1f} MB, {chunks} chunks of output, "
          f"{sum(f.stat().st_size for f in outputs.iterdir()) / 1e6:.1f} MB")


if __name__ == "__main__":
    main()
