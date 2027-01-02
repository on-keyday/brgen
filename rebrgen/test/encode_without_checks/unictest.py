#!/usr/bin/env python3
"""The unictest of some languages with `ebmgen --encode-without-checks` (ADR 0087): the code with the second
encode must compile for all formats of the inputs, and decode and encode must do what they did.

Only the first input of each .bgn is run: what is asked here is mostly if the code compiles.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/encode_without_checks/unictest.py -l go,cpp,ts:typescript-bigint,... [-j 2] [--every N] [--output DIR]

With --ebmgen-option and --sources, test/function_checks runs --no-function-check this way.

A language has its first option set, or the one after the `:`.
"""

import argparse
import json
import os
import pathlib as pl
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", required=True)
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("--every", type=int, default=1, help="only each N-th .bgn")
    parser.add_argument("--output", type=pl.Path, help="a directory for the results (<language>.json, <language>.log)")
    parser.add_argument("--ebmgen-option", default="--encode-without-checks", help="another option of ebmgen to test in the same way")
    parser.add_argument("--sources", help="only these .bgn (names without .bgn), and all of their inputs that decode accepts")
    args = parser.parse_args()

    config = json.loads((WORK_DIR / "test" / "unictest.json").read_text(encoding="utf-8"))
    first, accepted = {}, []
    sources = args.sources.split(",") if args.sources else []
    for entry in config["inputs"]:
        for item in json.loads(pl.Path(entry["file"].replace("$WORK_DIR", str(WORK_DIR))).read_text(encoding="utf-8")):
            first.setdefault(item["source"], item)
            if pl.PurePosixPath(item["source"]).stem in sources and not item["failure_case"]:
                accepted.append(item)
    inputs = [first[source] for source in sorted(first)][:: args.every]
    if sources:
        inputs = accepted

    failed = []
    with tempfile.TemporaryDirectory(prefix="encode_without_checks_") as tmp:
        out = args.output or pl.Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        for language, _, wanted in (name.partition(":") for name in args.languages.split(",")):
            runner = json.loads((WORK_DIR / "src" / "ebmcg" / f"ebm2{language}" / "unictest_runner.json").read_text(encoding="utf-8"))
            option_sets = runner.get("option_sets") or [{"name": "default", "setup_options": [], "run_options": []}]
            runner["option_sets"] = [s for s in option_sets if s["name"] == wanted] if wanted else option_sets[:1]
            for option_set in runner["option_sets"]:
                option_set["setup_options"] = [*option_set.get("setup_options", []), f"ebmgen:{args.ebmgen_option}"]
            runner_file, config_file = pl.Path(tmp) / f"{language}.runner.json", pl.Path(tmp) / f"{language}.config.json"
            runner_file.write_text(json.dumps(runner), encoding="utf-8")
            config_file.write_text(json.dumps({**config, "runners": [{"file": runner_file.as_posix()}], "inputs": inputs}), encoding="utf-8")
            result_file = (out / f"{language}.json").resolve()
            result_file.unlink(missing_ok=True)
            with open(out / f"{language}.log", "w", encoding="utf-8") as log:
                sp.run([sys.executable, "script/unictest.py", "--config", config_file, "--target-runner", f"ebm2{language}",
                        "--parallel-limit", str(args.jobs), "--output-json", result_file], cwd=WORK_DIR, env={**os.environ, "TMPDIR": tmp}, stdout=log, stderr=sp.STDOUT)
            if not result_file.exists():
                print(f"{language}: no result\n{(out / f'{language}.log').read_text(encoding='utf-8', errors='replace')[-2000:]}")
                failed.append(language)
                continue
            result = json.loads(result_file.read_text(encoding="utf-8"))
            bad = [r for r in result["results"] if not r["success"]]
            # what the generator refuses without the option too is not of interest here
            refused, broken = [], []
            for failure in result["setup_failures"] or []:
                command = failure.get("CommandFailure", {})
                source = command.get("source", "?")
                (refused if refuses(language, source, command.get("option_set"), pl.Path(tmp)) else broken).append(source)
            for r in bad:
                print(f"{language} FAIL {r['option_set']} {r['input_name']}: {str(r['output_stdout'])[-600:]}")
            for source in broken:
                print(f"{language} FAIL {source}: not generated, but without the option it is")
            print(f"{language}: {result['success_count']} passed, {len(bad) + len(broken)} failed, {len(refused)} refused with and without the option", flush=True)
            if bad or broken or not result["success_count"]:
                failed.append(language)
    print("failed: " + ", ".join(failed) if failed else "all passed")
    return 1 if failed else 0


def refuses(language: str, source: str, option_set: str | None, tmp: pl.Path) -> bool:
    """does the generator refuse the .bgn without the option that is tested"""
    ebm = tmp / "refused.ebm"
    runner = json.loads((WORK_DIR / "src" / "ebmcg" / f"ebm2{language}" / "unictest_runner.json").read_text(encoding="utf-8"))
    options = next((s.get("setup_options", []) for s in runner.get("option_sets", []) if s["name"] == option_set), [])
    for_ebmgen = [o.removeprefix("ebmgen:") for o in options if o.startswith("ebmgen:")]
    if sp.run([WORK_DIR / "tool" / "ebmgen", "-i", source, "-o", ebm, *for_ebmgen], capture_output=True).returncode != 0:
        return True
    command = [WORK_DIR / "tool" / f"ebm2{language}", "-i", ebm, *(o for o in options if not o.startswith("ebmgen:"))]
    return sp.run(command, capture_output=True).returncode != 0


if __name__ == "__main__":
    sys.exit(main())
