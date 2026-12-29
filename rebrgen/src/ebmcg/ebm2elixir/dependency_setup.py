#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2elixir unictest.
# Invoked by CI before running unictest for this runner.
import pathlib
import shutil
import subprocess
import tomllib

HERE = pathlib.Path(__file__).parent


def main() -> None:
    # unictest.py runs elixir and elixirc from PATH
    if not shutil.which("elixirc"):
        # the Erlang that is built already, instead of one from source
        subprocess.check_call(["mise", "settings", "erlang.compile=false"], cwd=HERE)
        subprocess.check_call(["mise", "install"], cwd=HERE)
        with open(HERE / "mise.toml", "rb") as f:
            for tool, version in tomllib.load(f)["tools"].items():
                subprocess.check_call(["mise", "use", "-g", f"{tool}@{version}"])
        subprocess.check_call(["mise", "exec", "--", "elixir", "--version"], cwd=HERE)
        return
    subprocess.check_call(["elixir", "--version"])


if __name__ == "__main__":
    main()
