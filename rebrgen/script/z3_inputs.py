#!/usr/bin/env python3
"""Makes inputs for formats with z3 (ebm2z3, ADR 0090), and looks for a language that treats one in another way.

    python script/z3_inputs.py make DIR [--source ../example/udp.bgn ...] [--time 10] [-j 2]
    python script/z3_inputs.py run DIR -l ebm2go:slice-io,ebm2c,... [--per-source 12] [-j 2]

make writes DIR/inputs.json, in the form of test/inputs.json, with an input for each branch of the decoder that was
reached, for each way that a decode ends, and the bytes of some values that encode takes. Without --source: all sources
of test/inputs.json, with the formats that are named there. DIR/sources.json says what was reached, and for how long an
input the search is complete; a source that is there is not done again.

run gives these inputs to unictest and writes each input for which a language does not do what ebm2python does to
DIR/split_<language>.json. What ebm2python does is in DIR/expected.json: "same" (decode, and encode gives the same
bytes), "other" (encode gives other bytes), "encode" or "decode" (that is refused). Each difference is a question,
not yet an error: the language can be right.
"""

import argparse
import concurrent.futures
import hashlib
import io
import itertools
import json
import os
import pathlib as pl
import re
import subprocess as sp
import sys

WORK_DIR = pl.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(WORK_DIR / "script"))


def known_formats() -> dict:
    """source -> the formats that test/inputs.json has of it."""
    formats = {}
    for file in ("test/inputs.json", "test/inputs_utf8.json"):
        for entry in json.loads((WORK_DIR / file).read_text(encoding="utf-8")):
            names = formats.setdefault(entry["source"], [])
            if entry["format_name"] not in names:
                names.append(entry["format_name"])
    return formats


def key_of(source: str) -> str:
    return pl.Path(source).stem + "_" + hashlib.sha256(source.encode()).hexdigest()[:6]


def outcomes(module_file: str, questions: list) -> list:
    """What the plain decoder and encoder do with each (format, input in hex). Runs in a process of its own."""
    import importlib.util

    spec = importlib.util.spec_from_file_location("z3_inputs_module", module_file)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    answers = []
    for name, text in questions:
        data, out, value = bytes.fromhex(text), io.BytesIO(), getattr(module, name)()
        try:
            value.decode(io.BytesIO(data))
        except Exception as e:
            answers.append(["decode", str(e)])
            continue
        try:
            value.encode(out)
        except Exception as e:
            answers.append(["encode", str(e)])
            continue
        # the bytes after the last field are not written
        answers.append(["same", ""] if out.getvalue() == data else ["other", out.getvalue().hex()])
    return answers


def make_source(directory: pl.Path, source: str, formats: list, options) -> dict:
    key = key_of(source)
    place = directory / "work" / key
    place.mkdir(parents=True, exist_ok=True)
    path = source.replace("$WORK_DIR", str(WORK_DIR))
    module, info = place / "module.py", place / "test_info.json"
    for command in (["tool/ebmgen", "-i", path, "-o", place / "a.ebm"],
                    ["tool/ebm2z3", "-i", place / "a.ebm", "-o", module, "--test-info", info]):
        done = sp.run([str(c) for c in command], cwd=WORK_DIR, capture_output=True, text=True, errors="replace")
        if done.returncode != 0:
            return {"source": source, "refused": done.stderr.strip()[-500:]}
    names = json.loads(info.read_text(encoding="utf-8")).get("type_names", {})
    names = {names.get(f, f): f for f in formats}
    limit = options.time * max(1, len(names)) + 60
    try:
        done = sp.run([sys.executable, str(module), *names, "--time", str(options.time), "--max-bytes", str(options.max_bytes),
                       "--check", options.check, "--out", str(place / "out")], capture_output=True, text=True, errors="replace", timeout=limit)
    except sp.TimeoutExpired:
        return {"source": source, "refused": f"no answer after {limit:.0f} seconds"}
    (place / "report.txt").write_text(done.stdout + done.stderr, encoding="utf-8")
    index = place / "out" / "index.json"
    if done.returncode not in (0, 1) or not index.exists():
        return {"source": source, "refused": done.stderr.strip()[-500:]}
    found = json.loads(index.read_text(encoding="utf-8"))
    reasons = {}
    for entry in found["inputs"]:
        if entry["input"] is not None:
            reasons.setdefault((entry["format"], entry["input"]), []).append(entry["reason"])
    questions = list(reasons)
    asked = sp.run([sys.executable, __file__, "outcomes", str(module)], input=json.dumps(questions), capture_output=True, text=True, check=True)
    inputs, expected = [], {}
    for n, ((name, data), (outcome, detail)) in enumerate(zip(questions, json.loads(asked.stdout))):
        input_name = f"z3_{key}_{n}"
        file = directory / "inputs" / f"{input_name}.dat"
        file.write_text(data, encoding="utf-8")
        inputs.append({"name": input_name, "binary": str(file), "format_name": names.get(name, name), "source": source,
                       "failure_case": outcome == "decode", "hex": True})
        expected[input_name] = {"outcome": outcome, "detail": detail, "input": data, "reasons": reasons[name, data]}
    failures = [e for e in found["inputs"] if e["reason"].startswith("FAILURE")]
    return {"source": source, "branches": found["branches"], "complete": found["complete"], "runs": found["runs"],
            "failures": failures, "inputs": inputs, "expected": expected}


def make(options):
    directory = pl.Path(options.directory).resolve()
    (directory / "inputs").mkdir(parents=True, exist_ok=True)
    (directory / "sources").mkdir(exist_ok=True)
    formats = known_formats()
    chosen = {("$WORK_DIR/" + pl.Path(os.path.relpath(s, WORK_DIR)).as_posix()): None for s in options.source} if options.source else formats
    open_ = [s for s in chosen if not (directory / "sources" / f"{key_of(s)}.json").exists()]
    with concurrent.futures.ThreadPoolExecutor(options.jobs) as pool:
        work = {pool.submit(make_source, directory, s, formats.get(s, []), options): s for s in open_}
        for done in concurrent.futures.as_completed(work):
            result = done.result()
            (directory / "sources" / f"{key_of(work[done])}.json").write_text(json.dumps(result), encoding="utf-8")
            print(f"{work[done]}: " + (f"refused: {result['refused']}" if "refused" in result else
                  f"{len(result['inputs'])} inputs, branches {result['branches']}, {len(result['failures'])} failures"), flush=True)
    results = [json.loads(p.read_text(encoding="utf-8")) for p in sorted((directory / "sources").glob("*.json"))]
    made = [r for r in results if "refused" not in r]
    (directory / "inputs.json").write_text(json.dumps([i for r in made for i in r["inputs"]], indent=1), encoding="utf-8")
    (directory / "expected.json").write_text(json.dumps({k: v for r in made for k, v in r["expected"].items()}, indent=1), encoding="utf-8")
    (directory / "sources.json").write_text(json.dumps([{k: v for k, v in r.items() if k not in ("inputs", "expected")} for r in results], indent=1), encoding="utf-8")
    total = {part: [sum(r["branches"].get(part, [0, 0])[i] for r in made) for i in (0, 1)] for part in ("decode", "encode", "other")}
    print(f"{len(made)} of {len(results)} sources, {sum(len(r['inputs']) for r in made)} inputs, {sum(r['complete'] for r in made)} complete; branches: " +
          ", ".join(f"{part} {a} of {b}" for part, (a, b) in total.items()))


def written_bytes(log: str):
    """The bytes that encode wrote, in hex, which unictest prints if they are not those of the input; None if it did not."""
    _, mark, dump = log.partition("Hex dump of output data:\n")
    if not mark:
        return None
    data = ""
    for line in dump.split("\n\n")[0].splitlines():
        if not re.match(r"[0-9a-f]{8}  ", line):
            break
        data += line[10:].split("|")[0].replace(" ", "")
    return data


def choose(inputs: list, expected: dict, count: int) -> list:
    """At most count inputs of each source: one of each format and way to end first, then the next of each."""
    groups = {}
    for i in inputs:
        e = expected[i["name"]]
        # an error is told by its text without the numbers, other outcomes by the length of the input
        way = re.sub(r"[0-9]+", "#", e["detail"]) if e["outcome"] in ("decode", "encode") else len(e["input"])
        groups.setdefault(i["source"], {}).setdefault((e["outcome"], i["format_name"], way), []).append(i)
    chosen = []
    for ways in groups.values():
        # the outcomes in turn: the many refused inputs must not leave out the few that decode
        by_outcome = {}
        for (outcome, _, _), group in ways.items():
            by_outcome.setdefault(outcome, []).append(group)
        rounds = [[g[n] for g in groups_ if n < len(g)] for n in range(max(map(len, ways.values()))) for groups_ in itertools.zip_longest(*by_outcome.values(), fillvalue=[])]
        chosen += itertools.islice(itertools.chain.from_iterable(rounds), count)
    return chosen


def run(options):
    directory = pl.Path(options.directory).resolve()
    expected = json.loads((directory / "expected.json").read_text(encoding="utf-8"))
    inputs = [i for i in json.loads((directory / "inputs.json").read_text(encoding="utf-8")) if options.k in i["source"]]
    if options.per_source:
        inputs = choose(inputs, expected, options.per_source)
    codes = {"same": 0, "encode": 20, "decode": 10}
    for language in options.languages.split(","):
        name, _, option_set = language.partition(":")
        file = language.replace(":", "_")
        config, result = directory / f"config_{file}.json", directory / f"result_{file}.json"
        config.write_text(json.dumps({"runners": [{"file": f"$WORK_DIR/{p.relative_to(WORK_DIR).as_posix()}"} for p in sorted(WORK_DIR.glob(f"src/*/{name}/unictest_runner.json"))],
                                      "inputs": inputs}), encoding="utf-8")
        result.unlink(missing_ok=True)
        command = [str(WORK_DIR.parent / "tool" / "unictest"), "-c", str(config), "--clean-tmp", "--prune-passed", "--shorter-path", "--parallel-limit", str(options.jobs),
                   "--output-json", str(result), "--target-runner", name] + (["--target-option-set", option_set] if option_set else [])
        done = sp.run(command, cwd=WORK_DIR, capture_output=True, text=True, errors="replace", env=os.environ | {"UNICTEST_ACCESSOR": "0"})
        if not result.exists():
            sys.exit(f"{language}: unictest gave no result\n{done.stdout[-2000:]}\n{done.stderr[-2000:]}")
        split, not_run = [], set()
        got = {r["input_name"]: r for r in json.loads(result.read_text(encoding="utf-8"))["results"]}
        for i in inputs:
            e, r = expected[i["name"]], got.get(i["name"])
            if r is None:
                not_run.add(i["source"])
                continue
            code = int(r["output_status"]) if r["output_status"] is not None else None
            if e["outcome"] == "other":
                agrees = written_bytes(r["output_stdout"]) == e["detail"]
            else:
                agrees = code == codes[e["outcome"]] and (code != 0 or r["success"])
            if not agrees:
                split.append({"input": i, "python": e, "code": code, "text": (r["output_stdout"][-700:] + r["output_stderr"][-700:])})
        (directory / f"split_{file}.json").write_text(json.dumps(split, indent=1), encoding="utf-8")
        print(f"{language}: {len(inputs) - len(split)} of {len(inputs)} as ebm2python, {len(split)} not; {len(not_run)} sources without a result", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    p = commands.add_parser("make")
    p.add_argument("directory")
    p.add_argument("--source", nargs="*")
    p.add_argument("--time", type=float, default=10, help="seconds for each format")
    p.add_argument("--max-bytes", type=int, default=32)
    p.add_argument("--check", default="roundtrip,build")
    p.add_argument("-j", "--jobs", type=int, default=2)
    p = commands.add_parser("run")
    p.add_argument("directory")
    p.add_argument("-l", "--languages", required=True)
    p.add_argument("-k", default="", help="only the sources with this text")
    p.add_argument("--per-source", type=int, default=0, help="at most this many inputs of each source, of each way to end first (default: all)")
    p.add_argument("-j", "--jobs", type=int, default=2)
    p = commands.add_parser("outcomes")  # for make
    p.add_argument("module")
    options = parser.parse_args()
    if options.command == "outcomes":
        print(json.dumps(outcomes(options.module, json.load(sys.stdin))))
    else:
        {"make": make, "run": run}[options.command](options)


if __name__ == "__main__":
    main()
