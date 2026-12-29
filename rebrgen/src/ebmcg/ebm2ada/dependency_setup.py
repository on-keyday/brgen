#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2ada unictest.
# Invoked by CI before running unictest for this runner.
#
# The Ubuntu images of GitHub Actions do not have a GNAT with Ada 2022 as it is used here: in a job,
# the release pinned here is downloaded, checked against its sha256, and its gnatmake and gnatchop
# are put on PATH for the next steps. Not its bin directory: that has a gcc of its own, which would
# take the place of the gcc of the other languages.
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import urllib.request

VERSION = "16.1.0-1"
SHA256 = "9f74f58a827a2ad40dd84c72a413e75ea52888e0d8f7e252fba4d26762402703"
NAME = f"gnat-x86_64-linux-{VERSION}"
URL = f"https://github.com/alire-project/GNAT-FSF-builds/releases/download/gnat-{VERSION}/{NAME}.tar.gz"
PROGRAMS = ("gnatmake", "gnatchop")


def install(root: pathlib.Path) -> pathlib.Path:
    """Unpacks GNAT below root; returns a directory with only PROGRAMS."""
    root.mkdir(parents=True, exist_ok=True)
    archive = root / f"{NAME}.tar.gz"
    digest = hashlib.sha256()
    try:
        with urllib.request.urlopen(URL, timeout=60) as response, open(archive, "wb") as f:
            while chunk := response.read(1 << 20):
                digest.update(chunk)
                f.write(chunk)
    except OSError as e:
        sys.exit(f"cannot download GNAT from {URL}: {e}")
    if digest.hexdigest() != SHA256:
        archive.unlink()
        sys.exit(f"{URL}: sha256 is {digest.hexdigest()}, not {SHA256}")
    subprocess.check_call(["tar", "-xzf", archive, "-C", root])
    archive.unlink()
    gnat_bin = root / NAME / "bin"
    if not (gnat_bin / "gnatmake").exists():
        sys.exit(f"{URL}: no {NAME}/bin/gnatmake in the archive")
    wrappers = root / "wrappers"
    wrappers.mkdir(exist_ok=True)
    for program in PROGRAMS:
        # gnatmake finds the gcc of GNAT on the PATH of its own process
        wrapper = wrappers / program
        wrapper.write_text(f'#!/bin/sh\nPATH="{gnat_bin}:$PATH" exec "{gnat_bin / program}" "$@"\n')
        wrapper.chmod(0o755)
    return wrappers


def main() -> None:
    # unictest.py runs gnatmake and gnatchop from PATH
    gnatmake = shutil.which("gnatmake")
    if not gnatmake or not shutil.which("gnatchop"):
        path_file = os.environ.get("GITHUB_PATH")
        if not path_file or sys.platform != "linux" or platform.machine() != "x86_64":
            print(f"install GNAT with Ada 2022 (tested with {VERSION}, {URL}) and put gnatmake and gnatchop on PATH")
            sys.exit(1)
        wrappers = install(pathlib.Path(os.environ["RUNNER_TEMP"]) / "gnat")
        with open(path_file, "a", encoding="utf-8") as f:
            f.write(f"{wrappers}\n")
        gnatmake = str(wrappers / "gnatmake")
    subprocess.check_call([gnatmake, "--version"])


if __name__ == "__main__":
    main()
