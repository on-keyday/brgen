"""Compile the generated code of a test once for all of its inputs."""

import json
import os
import pathlib as pl
import subprocess as sp
import time
from typing import Callable

import unictest_report

# All the compiles of a run may be queued before the one that is waited for.
COMPILE_WAIT_SECONDS = 1500


def compile_once(
    proj_dir: pl.Path, compile_fn: Callable[[pl.Path], sp.CompletedProcess]
) -> sp.CompletedProcess:
    """Compile the project in proj_dir, or take the result of the test that did.

    Many inputs share a generated file and a format, and a compile costs
    seconds. The test that creates proj_dir calls compile_fn and leaves its
    result there; the others wait for it. compile_fn must capture its output
    as text.
    """
    result_path = proj_dir / "compile_result.json"
    try:
        os.mkdir(proj_dir)
        owner = True
    except FileExistsError:
        owner = False
    if owner:
        result = compile_fn(proj_dir)
        tmp_path = proj_dir / "compile_result.json.tmp"
        with open(tmp_path, "w", encoding="utf-8") as f:
            json.dump([result.returncode, result.stdout, result.stderr], f)
        os.replace(tmp_path, result_path)
        return result
    deadline = time.monotonic() + COMPILE_WAIT_SECONDS
    while not result_path.exists():
        if time.monotonic() > deadline:
            unictest_report.fail(
                "harness",
                f"no compile result in {proj_dir} after {COMPILE_WAIT_SECONDS}s "
                "(the test that compiles it was stopped?)",
            )
        time.sleep(0.2)
    with open(result_path, encoding="utf-8") as f:
        code, out, err = json.load(f)
    return sp.CompletedProcess([], code, out, err)


def candidate_formats(runner_dir: pl.Path, format_name: str) -> list[str] | None:
    """The formats of the source that the inputs test, written by the setup.

    A runner compiles the generated code once for all of them, with a test
    program that takes the format as an argument, instead of once for each.
    None if the list is not there (a setup of an older form) or does not have
    format_name: the runner compiles for format_name alone.
    """
    try:
        with open(runner_dir / "candidate_formats.json", encoding="utf-8") as f:
            formats = json.load(f)
    except (OSError, ValueError):
        return None
    if not isinstance(formats, list) or format_name not in formats:
        return None
    return [f for f in formats if isinstance(f, str)]
