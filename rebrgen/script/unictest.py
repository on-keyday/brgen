import argparse
import json
import os
import subprocess as sp
import sys
import pathlib as pl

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

# Everything but --config goes to the unictest binary as it is.
parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
parser.add_argument("-c", "--config", default="test/unictest.json")
args, unictest_args = parser.parse_known_args()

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
        + unictest_args,
        stdout=sys.stdout,
        stderr=sys.stderr,
    )
except sp.CalledProcessError as e:
    sys.exit(e.returncode)
