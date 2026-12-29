#!/usr/bin/env python3
# Install toolchain/system dependencies for ebm2elixir unictest.
# Invoked by CI before running unictest for this runner.
#
# The Ubuntu images of GitHub Actions do not have Elixir: in a job, the builds of the
# hex.pm team (Erlang/OTP for the Ubuntu of the job, and Elixir) pinned here are
# downloaded, checked against their sha256 and put on PATH for the next steps. mise is
# not used: it has no built Erlang for Ubuntu 26.04.
import hashlib
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import urllib.request

OTP = "28.5.0.9"
# the sha256 for each VERSION_ID of Ubuntu, from https://builds.hex.pm/builds/otp/amd64/ubuntu-<id>/builds.txt
OTP_SHA256 = {
    "24.04": "3ad819b0b70b89312b7a9420ed0f77448a1f5970a5fb577bd44321231496c15d",
    "26.04": "cb90484220ff7b020c7815eea45e9fc0269ba526b1359c78fc1963a23959cea8",
}
# from https://builds.hex.pm/builds/elixir/builds.txt
ELIXIR = "v1.20.5-otp-28"
ELIXIR_SHA256 = "47720f3b11a66bbebeeabb4af045c35084b3f9544bb82d9e67d78d3f77e45c09"


def download(url: str, sha256: str, archive: pathlib.Path) -> None:
    digest = hashlib.sha256()
    with urllib.request.urlopen(url, timeout=60) as response, open(archive, "wb") as f:
        while chunk := response.read(1 << 20):
            digest.update(chunk)
            f.write(chunk)
    if digest.hexdigest() != sha256:
        archive.unlink()
        sys.exit(f"{url}: sha256 is {digest.hexdigest()}, not {sha256}")


def install(root: pathlib.Path, ubuntu: str) -> list[str]:
    root.mkdir(parents=True, exist_ok=True)
    archive = root / "otp.tar.gz"
    download(f"https://builds.hex.pm/builds/otp/amd64/ubuntu-{ubuntu}/OTP-{OTP}.tar.gz", OTP_SHA256[ubuntu], archive)
    subprocess.check_call(["tar", "-xzf", archive, "-C", root])
    archive.unlink()
    otp = root / f"OTP-{OTP}"
    # writes the path of the directory into its scripts
    subprocess.check_call([otp / "Install", "-minimal", otp], cwd=otp)
    archive = root / "elixir.zip"
    download(f"https://builds.hex.pm/builds/elixir/{ELIXIR}.zip", ELIXIR_SHA256, archive)
    # unzip keeps the executable bits, which zipfile does not
    subprocess.check_call(["unzip", "-q", "-o", archive, "-d", root / "elixir"])
    archive.unlink()
    return [str(otp / "bin"), str(root / "elixir" / "bin")]


def main() -> None:
    # unictest.py runs elixir and elixirc from PATH
    if not shutil.which("elixirc"):
        path_file = os.environ.get("GITHUB_PATH")
        ubuntu = platform.freedesktop_os_release().get("VERSION_ID") if sys.platform == "linux" else None
        if not path_file or platform.machine() != "x86_64" or ubuntu not in OTP_SHA256:
            print("install Elixir 1.20 with Erlang/OTP 28 (https://elixir-lang.org/install.html), and put elixir and elixirc on PATH")
            sys.exit(1)
        bins = install(pathlib.Path(os.environ["RUNNER_TEMP"]) / "elixir", ubuntu)
        with open(path_file, "a", encoding="utf-8") as f:
            f.write("".join(b + "\n" for b in bins))
        os.environ["PATH"] = os.pathsep.join([*bins, os.environ["PATH"]])
    subprocess.check_call(["elixir", "--version"])


if __name__ == "__main__":
    main()
