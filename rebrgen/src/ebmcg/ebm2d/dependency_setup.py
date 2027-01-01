#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2d unictest.
# Invoked by CI before running unictest for this runner.
#
# The generated code is checked with LDC 1.43.0 (ADR 0082): in a job, the official build (the
# same one as script/sandbox/Containerfile) is downloaded, checked against its sha256 and put on
# PATH for the next steps. ldc2 links through the C compiler of the job.
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import urllib.request

LDC = "1.43.0"
LDC_URL = f"https://github.com/ldc-developers/ldc/releases/download/v{LDC}/ldc2-{LDC}-linux-x86_64.tar.xz"
LDC_SHA256 = "35805db60f47fd1a162b2035da84d96beec37e6d1e7b1edf60498a90acfaedce"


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
    archive = root / "ldc.tar.xz"
    download(LDC_URL, LDC_SHA256, archive)
    subprocess.check_call(["tar", "-xJf", archive, "-C", root, "--strip-components=1"])
    archive.unlink()
    return str(root / "bin")


def installed_version() -> str | None:
    ldc2 = shutil.which("ldc2")
    if not ldc2:
        return None
    out = subprocess.run([ldc2, "--version"], capture_output=True, text=True).stdout
    first = out.splitlines()[0] if out else ""
    # LDC - the LLVM D compiler (1.43.0):
    return first.split("(")[1].split(")")[0] if "(" in first else None


def main() -> None:
    # unictest.py runs ldc2 from PATH
    if installed_version() != LDC:
        path_file = os.environ.get("GITHUB_PATH")
        if not path_file or sys.platform != "linux" or platform.machine() != "x86_64":
            print(f"install LDC {LDC} (https://github.com/ldc-developers/ldc/releases), and put ldc2 on PATH")
            sys.exit(1)
        bin_dir = install(pathlib.Path(os.environ["RUNNER_TEMP"]) / "ldc")
        with open(path_file, "a", encoding="utf-8") as f:
            f.write(bin_dir + "\n")
        os.environ["PATH"] = os.pathsep.join([bin_dir, os.environ["PATH"]])
    subprocess.check_call(["ldc2", "--version"])


if __name__ == "__main__":
    main()
