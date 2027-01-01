#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2nim unictest.
# Invoked by CI before running unictest for this runner.
#
# The nim of apt (Ubuntu 26.04) is 2.2.4, and the generated code is checked with 2.4.4: in a job,
# the official build of Nim 2.4.4 (the same one as script/sandbox/Containerfile) is downloaded,
# checked against its sha256 and put on PATH for the next steps. nim compiles through the C
# compiler of the job (gcc).
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import urllib.request

NIM = "2.4.4"
NIM_URL = f"https://nim-lang.org/download/nim-{NIM}-linux_x64.tar.xz"
NIM_SHA256 = "8b6b8f7c633d2dd90051dbf22ab3b7cbac24a59d33dcf9a6426dceac2ac4ecd2"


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
    archive = root / "nim.tar.xz"
    download(NIM_URL, NIM_SHA256, archive)
    subprocess.check_call(["tar", "-xJf", archive, "-C", root, "--strip-components=1", "--exclude=*/doc", "--exclude=*/c_code"])
    archive.unlink()
    return str(root / "bin")


def installed_version() -> str | None:
    nim = shutil.which("nim")
    if not nim:
        return None
    out = subprocess.run([nim, "--version"], capture_output=True, text=True).stdout
    first = out.splitlines()[0] if out else ""
    return first.split("Version ")[1].split(" ")[0] if "Version " in first else None


def main() -> None:
    # unictest.py runs nim from PATH
    if installed_version() != NIM:
        path_file = os.environ.get("GITHUB_PATH")
        if not path_file or sys.platform != "linux" or platform.machine() != "x86_64":
            print(f"install Nim {NIM} (https://nim-lang.org/install.html), and put nim on PATH")
            sys.exit(1)
        bin_dir = install(pathlib.Path(os.environ["RUNNER_TEMP"]) / "nim")
        with open(path_file, "a", encoding="utf-8") as f:
            f.write(bin_dir + "\n")
        os.environ["PATH"] = os.pathsep.join([bin_dir, os.environ["PATH"]])
    subprocess.check_call(["nim", "--version"])


if __name__ == "__main__":
    main()
