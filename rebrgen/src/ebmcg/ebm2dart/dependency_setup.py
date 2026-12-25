#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2dart unictest.
# Invoked by CI before running unictest for this runner.
#
# The Ubuntu images of GitHub Actions do not have Dart: in a job, the SDK pinned
# here is downloaded, checked against its sha256 and put on PATH for the next steps.
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import urllib.request

VERSION = "3.14.5"
SHA256 = "a3adc63537fd9b84a3cc53bd3efff002f9360afb73ca9da6c43e1295e1b1051c"
URL = f"https://storage.googleapis.com/dart-archive/channels/stable/release/{VERSION}/sdk/dartsdk-linux-x64-release.zip"


def install(root: pathlib.Path) -> str:
    root.mkdir(parents=True, exist_ok=True)
    archive = root / "dart-sdk.zip"
    digest = hashlib.sha256()
    with urllib.request.urlopen(URL, timeout=60) as response, open(archive, "wb") as f:
        while chunk := response.read(1 << 20):
            digest.update(chunk)
            f.write(chunk)
    if digest.hexdigest() != SHA256:
        archive.unlink()
        sys.exit(f"{URL}: sha256 is {digest.hexdigest()}, not {SHA256}")
    # unzip keeps the executable bits, which zipfile does not
    subprocess.check_call(["unzip", "-q", "-o", archive, "-d", root])
    archive.unlink()
    return str(root / "dart-sdk" / "bin")


def main() -> None:
    # unictest.py runs dart from PATH (or the path in DART). 3.3 or later: the enums are extension types
    dart = shutil.which("dart")
    if not dart:
        path_file = os.environ.get("GITHUB_PATH")
        if not path_file or sys.platform != "linux" or platform.machine() != "x86_64":
            print("install the Dart SDK (3.3 or later) from https://dart.dev/get-dart, and put dart on PATH, or set DART to its path")
            sys.exit(1)
        bin_dir = install(pathlib.Path(os.environ["RUNNER_TEMP"]) / "dart")
        with open(path_file, "a", encoding="utf-8") as f:
            f.write(bin_dir + "\n")
        dart = os.path.join(bin_dir, "dart")
    subprocess.check_call([dart, "--version"])


if __name__ == "__main__":
    main()
