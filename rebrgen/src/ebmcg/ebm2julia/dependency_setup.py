#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2julia unictest.
# Invoked by CI before running unictest for this runner.
#
# The generated code is checked with Julia 1.13.6 (ADR 0085): in a job, the official build (the
# same one as script/sandbox/Containerfile) is downloaded, checked against its sha256 and put on
# PATH for the next steps.
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import urllib.request

JULIA = "1.13.6"
JULIA_URL = f"https://julialang-s3.julialang.org/bin/linux/x64/1.13/julia-{JULIA}-linux-x86_64.tar.gz"
JULIA_SHA256 = "5c923112d17f34613af246c216112d613d57d089a0bf7d36675b2b0af18b794d"


def download(url: str, sha256: str, archive: pathlib.Path) -> None:
    digest = hashlib.sha256()
    with urllib.request.urlopen(url, timeout=60) as response, open(archive, "wb") as f:
        while chunk := response.read(1 << 20):
            digest.update(chunk)
            f.write(chunk)
    if digest.hexdigest() != sha256:
        archive.unlink()
        sys.exit(f"{url}: sha256 is {digest.hexdigest()}, not {sha256}")


def install(root: pathlib.Path) -> str:
    root.mkdir(parents=True, exist_ok=True)
    archive = root / "julia.tar.gz"
    download(JULIA_URL, JULIA_SHA256, archive)
    subprocess.check_call(["tar", "-xzf", archive, "-C", root, "--strip-components=1"])
    archive.unlink()
    return str(root / "bin")


def installed_version() -> str | None:
    julia = shutil.which("julia")
    if not julia:
        return None
    out = subprocess.run([julia, "--version"], capture_output=True, text=True).stdout
    # julia version 1.13.6
    return out.split()[-1] if out.strip() else None


def main() -> None:
    # unictest.py runs julia from PATH
    if installed_version() != JULIA:
        path_file = os.environ.get("GITHUB_PATH")
        if not path_file or sys.platform != "linux" or platform.machine() != "x86_64":
            print(f"install Julia {JULIA} (https://julialang.org/downloads/), and put julia on PATH")
            sys.exit(1)
        bin_dir = install(pathlib.Path(os.environ["RUNNER_TEMP"]) / "julia")
        with open(path_file, "a", encoding="utf-8") as f:
            f.write(bin_dir + "\n")
        os.environ["PATH"] = os.pathsep.join([bin_dir, os.environ["PATH"]])
    subprocess.check_call(["julia", "--version"])


if __name__ == "__main__":
    main()
