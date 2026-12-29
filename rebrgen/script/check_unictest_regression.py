#!/usr/bin/env python3
"""Fail when a case that passed on main does not pass in this run.

The baseline is the snapshot on the ``unictest-history`` branch of the nearest
ancestor of HEAD, so a branch is compared with the main it was made from, not
with a main that has moved on. See ADR 0053.

A case counts as a regression when it passed in the baseline and one of these holds

- it ran and failed
- it did not run although the input is still registered: its code was not
  generated or did not build. Such a case is only in ``setup_failures``, so
  comparing ``results`` alone misses it.
- it passes, but its accessor check (docs/unictest_accessor.md) was ``ok`` and is
  ``fail`` now. That check does not change pass / fail of the case. A baseline
  without the status of the check is not compared.

A check that was ``ok`` and is now neither ``ok`` nor ``fail`` (``unsupported``,
``skipped``, or no line at all) is listed, not counted.

Inputs and runners that were removed or renamed are listed, not counted.
"""

import argparse
import collections
import glob
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from record_unictest_history import _case_key, _first_error_line, accessor_result  # noqa: E402

HISTORY_REF = "origin/unictest-history"


def _git(*args):
    return subprocess.run(["git", *args], check=True, capture_output=True, encoding="utf-8").stdout


def find_baseline(head, history_ref):
    recorded = set(_git("ls-tree", "--name-only", history_ref, "runs/").split())
    for sha in _git("rev-list", head).split():
        path = "runs/{}.json".format(sha)
        if path in recorded:
            return sha, json.loads(_git("show", "{}:{}".format(history_ref, path)))
    return None


def registered_inputs(test_dir):
    names = set()
    for path in glob.glob(os.path.join(test_dir, "inputs*.json")):
        with open(path, encoding="utf-8") as f:
            names |= {entry["name"] for entry in json.load(f)}
    return names


def compare(baseline, current, inputs):
    """(failed, not_run, removed): lists of case keys that passed in the baseline."""
    now = {_case_key(r): bool(r.get("success")) for r in current["results"]}
    runners = {r["runner"] for r in current["results"]}
    for failure in current.get("setup_failures", []):
        runners |= {body["runner"] for body in failure.values() if isinstance(body, dict) and "runner" in body}
    failed, not_run, removed = [], [], []
    for case in baseline["results"]:
        if not case.get("success"):
            continue
        key = _case_key(case)
        if key in now:
            if not now[key]:
                failed.append(key)
        elif case["input_name"] in inputs and case["runner"] in runners:
            not_run.append(key)
        else:
            removed.append(key)
    return sorted(failed), sorted(not_run), sorted(removed)


def compare_accessor(baseline, current):
    """(failed, not_checked): case keys whose accessor check was ok, among the cases that pass now."""
    now = {_case_key(r): accessor_result(r) for r in current["results"] if r.get("success")}
    failed, not_checked = {}, {}
    for case in baseline["results"]:
        key = _case_key(case)
        if case.get("accessor") != "ok" or key not in now:
            continue
        status, reason = now[key] or ("no result", "")
        if status == "fail":
            failed[key] = reason
        elif status != "ok":
            not_checked[key] = "{}: {}".format(status, reason) if reason else status
    return failed, not_checked


def _table(title, keys, errors):
    lines = ["### {} ({})".format(title, len(keys)), "", "| case | error |", "|---|---|"]
    for key in keys[:100]:
        lines.append("| `{}` | {} |".format(key, (errors.get(key) or "").replace("|", "\\|")[:160]))
    if len(keys) > 100:
        lines.append("| ... {} more | |".format(len(keys) - 100))
    return lines + [""]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--results", required=True, help="merged test_results.json of this run")
    ap.add_argument("--test-dir", default="rebrgen/test", help="directory of inputs*.json")
    ap.add_argument("--head", default="HEAD")
    ap.add_argument("--history-ref", default=HISTORY_REF)
    ap.add_argument("--out", help="append a Markdown report to this file")
    args = ap.parse_args()

    found = find_baseline(args.head, args.history_ref)
    if found is None:
        sys.exit("no ancestor of {} is recorded in {}".format(args.head, args.history_ref))
    sha, baseline = found
    with open(args.results, encoding="utf-8") as f:
        current = json.load(f)
    failed, not_run, removed = compare(baseline, current, registered_inputs(args.test_dir))
    accessor_failed, accessor_not_checked = compare_accessor(baseline, current)
    errors = {_case_key(r): _first_error_line(r) for r in current["results"] if not r.get("success")}

    lines = ["## Cases that passed at `{}` and do not now: {}".format(sha[:12], len(failed) + len(not_run) + len(accessor_failed)), ""]
    if failed:
        lines += _table("Failed", failed, errors)
    if not_run:
        lines += _table("Did not run (code generation or build failed)", not_run, {})
    if accessor_failed:
        lines += _table("The accessor check was ok and fails (docs/unictest_accessor.md)", sorted(accessor_failed), accessor_failed)
    if accessor_not_checked:
        lines += _table("Not counted: the accessor check was ok and is not done", sorted(accessor_not_checked), accessor_not_checked)
    if removed:
        by_input = collections.Counter(key.split("/")[1] for key in removed)
        lines += ["Removed or renamed, not counted: " + ", ".join("`{}` x{}".format(n, c) for n, c in sorted(by_input.items())), ""]
    report = "\n".join(lines)
    print(report)
    if args.out:
        with open(args.out, "a", encoding="utf-8") as f:
            f.write(report + "\n")
    if failed or not_run or accessor_failed:
        sys.exit(1)


if __name__ == "__main__":
    main()
