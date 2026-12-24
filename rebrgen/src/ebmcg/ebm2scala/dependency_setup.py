#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2scala unictest.
# Invoked by CI before running unictest for this runner.
#
# scala-cli is pinned via mise.toml (aqua backend). Same shim caveat as
# ebm2zig: unictest.py invokes `scala-cli` from a generated scala_proj
# directory where no mise.toml is visible, so the local pins are mirrored
# into the global mise config.
import pathlib
import subprocess
import tempfile
import tomllib

HERE = pathlib.Path(__file__).parent


def fetch_compiler() -> None:
    # Compile and run one small program with the options of unictest.py, so that
    # the compiler is fetched once here and not by the first tests in parallel. If
    # it cannot be fetched, stop here instead of failing every test after minutes.
    with tempfile.TemporaryDirectory() as d:
        (pathlib.Path(d) / "Main.scala").write_text(
            'object Main { def main(args: Array[String]): Unit = println("ok") }\n',
            encoding="utf-8",
        )
        scala_cli = ["mise", "exec", "--", "scala-cli", "--power"]
        subprocess.check_call(scala_cli + ["compile", "--server=false", "."], cwd=d)
        subprocess.check_call(
            scala_cli + ["run", "--server=false", ".", "--main-class", "Main"], cwd=d
        )


def main() -> None:
    subprocess.check_call(["mise", "install"], cwd=HERE)
    with open(HERE / "mise.toml", "rb") as f:
        cfg = tomllib.load(f)
    for tool, version in cfg.get("tools", {}).items():
        subprocess.check_call(["mise", "use", "-g", f"{tool}@{version}"])
    fetch_compiler()


if __name__ == "__main__":
    main()
