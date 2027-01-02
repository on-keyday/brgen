#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2odin unictest.
# Invoked by CI before running unictest for this runner.
#
# The generated code is checked with Odin dev-2026-12 (ADR 0084): in a job, the official build (the
# same one as script/sandbox/Containerfile) is downloaded, checked against its sha256 and put on
# PATH for the next steps. odin links through the clang of the job.
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import urllib.request

ODIN = "dev-2026-12"
ODIN_URL = f"https://github.com/odin-lang/Odin/releases/download/{ODIN}/odin-linux-amd64-{ODIN}.tar.gz"
ODIN_SHA256 = "ba6a84b22abf05827792352b859a573ddca5c25c7fd1743ca9194609b11fec01"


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
    archive = root / "odin.tar.gz"
    download(ODIN_URL, ODIN_SHA256, archive)
    subprocess.check_call(["tar", "-xzf", archive, "-C", root, "--strip-components=1", "--exclude=*/examples"])
    archive.unlink()
    return str(root)


def installed_version() -> str | None:
    odin = shutil.which("odin")
    if not odin:
        return None
    # odin version dev-2026-12-nightly:709b1cf
    out = subprocess.run([odin, "version"], capture_output=True, text=True).stdout.split()
    return out[-1] if out else None


def main() -> None:
    # unictest.py runs odin from PATH
    if not (installed_version() or "").startswith(ODIN):
        path_file = os.environ.get("GITHUB_PATH")
        if not path_file or sys.platform != "linux" or platform.machine() != "x86_64":
            print(f"install Odin {ODIN} (https://github.com/odin-lang/Odin/releases), and put odin on PATH")
            sys.exit(1)
        root = install(pathlib.Path(os.environ["RUNNER_TEMP"]) / "odin")
        with open(path_file, "a", encoding="utf-8") as f:
            f.write(root + "\n")
        os.environ["PATH"] = os.pathsep.join([root, os.environ["PATH"]])
    subprocess.check_call(["odin", "version"])


if __name__ == "__main__":
    main()
