import argparse
import json
import os
import subprocess as sp
import sys
import pathlib as pl

import unictest_inputs

try:
    with open("build_config.json", "r") as f:
        build_config = json.load(f)
    print("Loaded build_config.json", flush=True)
except FileNotFoundError:
    print("build_config.json not found")
    exit(1)

BRGEN_DIR = build_config.get("BRGEN_DIR", "../")
TOOL_PATH = pl.Path(BRGEN_DIR) / "tool"
UNICTEST = TOOL_PATH / "unictest"
if os.name == "nt":
    UNICTEST = UNICTEST.with_suffix(".exe")


def write_part(config_path: str, part: str, out_dir: pl.Path) -> str:
    """Write a config with the inputs of one part of ``config_path``; return its path.

    ``part`` is ``i/n``, i from 1 to n. The sources, not the inputs, are divided: the
    inputs of a source stay together, so nothing is generated or compiled in two parts,
    and the parts together have every input once.
    """
    index, count = (int(x) for x in part.split("/"))
    if not 1 <= index <= count:
        raise ValueError(f"--part {part}: must be i/n with 1 <= i <= n")
    work_dir = pl.Path.cwd().as_posix()
    with open(config_path, "r", encoding="utf-8") as f:
        config = json.load(f)
    loaded = []
    for entry in config["inputs"]:
        with open(entry["file"].replace("$WORK_DIR", work_dir), "r", encoding="utf-8") as f:
            loaded.append((entry, json.load(f)))
    sources = sorted({x["source"] for _, inputs in loaded for x in inputs})
    mine = {s for i, s in enumerate(sources) if i % count == index - 1}
    out_dir.mkdir(parents=True, exist_ok=True)
    config["inputs"] = []
    total = 0
    for i, (entry, inputs) in enumerate(loaded):
        inputs = [x for x in inputs if x["source"] in mine]
        total += len(inputs)
        path = out_dir / f"inputs_{i}.json"
        path.write_text(json.dumps(inputs), encoding="utf-8")
        config["inputs"].append({**entry, "file": path.resolve().as_posix()})
    path = out_dir / "unictest.json"
    path.write_text(json.dumps(config), encoding="utf-8")
    print(f"part {part}: {len(mine)} of {len(sources)} sources, {total} inputs", flush=True)
    return path.as_posix()


# Everything but --config and --part goes to the unictest binary as it is.
parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
parser.add_argument("-c", "--config", default="test/unictest.json")
parser.add_argument("--part")
# The directories of the tests that passed, and of a runner and a source whose tests all passed (the
# generated code, the built programs), are removed as the run goes (unictest --prune-passed): a run
# of many sources would otherwise keep all of them to the end. --keep-passed keeps them.
parser.add_argument("--keep-passed", action="store_true")
args, unictest_args = parser.parse_known_args()

# The inputs made by a script (unictest_inputs.py): stop here, naming the script, if one is missing
selected = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
selected.add_argument("--target-input", action="append", default=[])
selected.add_argument("--target-group", action="append", default=[])
selected_args, _ = selected.parse_known_args(unictest_args)
missing = unictest_inputs.missing_generated(args.config, pl.Path.cwd(), selected_args.target_input, selected_args.target_group)
if missing:
    print(unictest_inputs.message(missing), file=sys.stderr)
    sys.exit(2)

if args.part:
    args.config = write_part(args.config, args.part, pl.Path("save/unictest_part") / args.part.replace("/", "_of_"))

try:
    sp.check_call(
        [
            UNICTEST.as_posix(),
            "-c",
            args.config,
            "--save-tmp-dir",
            "--clean-tmp",
            "--shorter-path",
        ]
        + ([] if args.keep_passed or "--prune-passed" in unictest_args else ["--prune-passed"])
        + unictest_args,
        stdout=sys.stdout,
        stderr=sys.stderr,
    )
except sp.CalledProcessError as e:
    sys.exit(e.returncode)
