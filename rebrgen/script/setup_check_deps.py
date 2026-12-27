#!/usr/bin/env python3
"""Install the dependencies of several runners for the checks of test/ in one CI job.

    python script/setup_check_deps.py ebm2go ebm2rust ebm2c ...

Runs the dependency_setup.py of each runner (as script/setup_runner_deps.py does for
one), then makes the tools of its mise.toml the global ones: the checks run the
compilers in work directories outside of the runner dir, where the mise.toml of the
runner is not seen.
"""
import pathlib as pl
import subprocess as sp
import sys
import tomllib

sys.path.insert(0, str(pl.Path(__file__).resolve().parent))
from setup_runner_deps import resolve_runner_dir  # noqa: E402


def main() -> int:
    if len(sys.argv) < 2:
        print(f"usage: {sys.argv[0]} <runner_name>...", file=sys.stderr)
        return 2
    for runner in sys.argv[1:]:
        runner_dir = resolve_runner_dir(runner)
        print(f"== {runner}", flush=True)
        sp.check_call([sys.executable, str(runner_dir / "dependency_setup.py")])
        mise_toml = runner_dir / "mise.toml"
        if not mise_toml.exists():
            continue
        with open(mise_toml, "rb") as f:
            tools = tomllib.load(f).get("tools", {})
        for tool, version in tools.items():
            sp.check_call(["mise", "use", "-g", f"{tool}@{version}"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
