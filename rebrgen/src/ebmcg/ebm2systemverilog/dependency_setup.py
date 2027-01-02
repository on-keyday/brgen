#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2systemverilog unictest.
# Invoked by CI before running unictest for this runner.
#
# The generated code is checked with Verilator 5.054 (ADR 0086); `verilator --binary` needs 5.002 or
# later, and only 5.054 is tested. Ubuntu has no package of it, so a job builds the release from
# source (as script/sandbox/Containerfile does), checked against its sha256, into
# ~/.cache/bgn-verilator/<version>, which the workflow keeps in a cache (a build takes about 10
# minutes on 4 cores). The bin directory is put on PATH for the next steps.
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile
import urllib.request

VERILATOR = "5.054"
VERILATOR_URL = f"https://github.com/verilator/verilator/archive/refs/tags/v{VERILATOR}.tar.gz"
VERILATOR_SHA256 = "18658731b46922ef660bcb650be0aa503d751e5c17eb9d4644fdfabb11835198"
PREFIX = pathlib.Path.home() / ".cache" / "bgn-verilator" / VERILATOR
# to build Verilator (the generated C++ needs make, a C++ compiler and perl, which the runner has)
BUILD_PACKAGES = ["autoconf", "flex", "bison", "help2man", "libfl-dev", "zlib1g-dev", "ccache"]


def download(url: str, sha256: str, archive: pathlib.Path) -> None:
    digest = hashlib.sha256()
    with urllib.request.urlopen(url, timeout=60) as response, open(archive, "wb") as f:
        while chunk := response.read(1 << 20):
            digest.update(chunk)
            f.write(chunk)
    if digest.hexdigest() != sha256:
        archive.unlink()
        sys.exit(f"{url}: sha256 is {digest.hexdigest()}, not {sha256}")


def build() -> None:
    subprocess.check_call(["sudo", "apt-get", "install", "-y", *BUILD_PACKAGES])
    with tempfile.TemporaryDirectory() as tmp:
        src = pathlib.Path(tmp)
        archive = src / "verilator.tar.gz"
        download(VERILATOR_URL, VERILATOR_SHA256, archive)
        subprocess.check_call(["tar", "-xzf", archive, "-C", src, "--strip-components=1"])
        subprocess.check_call(["autoconf"], cwd=src)
        subprocess.check_call(["./configure", f"--prefix={PREFIX}"], cwd=src, stdout=subprocess.DEVNULL)
        subprocess.check_call(["make", f"-j{os.cpu_count() or 2}"], cwd=src, stdout=subprocess.DEVNULL)
        subprocess.check_call(["make", "install"], cwd=src, stdout=subprocess.DEVNULL)
    for debug in (PREFIX / "bin").glob("*_dbg"):
        debug.unlink()


def installed_version(verilator: str | None) -> str | None:
    if not verilator:
        return None
    out = subprocess.run([verilator, "--version"], capture_output=True, text=True).stdout
    # Verilator 5.054 2026-11-01 rev ...
    words = out.split()
    return words[1] if len(words) > 1 else None


def main() -> None:
    # unictest.py runs verilator from PATH
    if installed_version(shutil.which("verilator")) == VERILATOR:
        subprocess.check_call(["verilator", "--version"])
        return
    path_file = os.environ.get("GITHUB_PATH")
    if not path_file or sys.platform != "linux" or platform.machine() != "x86_64":
        print(f"install Verilator {VERILATOR} (https://verilator.org/guide/latest/install.html), and put verilator on PATH")
        sys.exit(1)
    bin_dir = PREFIX / "bin"
    if installed_version(str(bin_dir / "verilator")) != VERILATOR:
        shutil.rmtree(PREFIX, ignore_errors=True)
        build()
    # the runtime of the generated C++ is built by each test: ccache keeps it (OBJCACHE)
    if shutil.which("ccache") and (env_file := os.environ.get("GITHUB_ENV")):
        with open(env_file, "a", encoding="utf-8") as f:
            f.write("OBJCACHE=ccache\n")
    with open(path_file, "a", encoding="utf-8") as f:
        f.write(str(bin_dir) + "\n")
    subprocess.check_call([bin_dir / "verilator", "--version"])


if __name__ == "__main__":
    main()
