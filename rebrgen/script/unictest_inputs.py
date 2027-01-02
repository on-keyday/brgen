"""Check, before unictest runs, that the inputs made by a script are there.

Large inputs are not kept in the repository: an entry of an inputs file names the
script that makes its binary in "generated_by" (relative to the work directory).
If such a binary is missing, the run stops at once and says which script to run,
instead of failing each test of the input with a read error.
"""

import json
import pathlib as pl


def missing_generated(config_path: str, work_dir: pl.Path, target_inputs=(), target_groups=()) -> list[tuple[str, str, str]]:
    """(input name, binary path, generated_by) of each selected input whose binary is missing."""
    with open(config_path, "r", encoding="utf-8") as f:
        config = json.load(f)
    missing = []
    for entry in config.get("inputs", []):
        if "file" not in entry:
            continue
        group = entry.get("group")
        if target_groups and group not in target_groups:
            continue
        with open(entry["file"].replace("$WORK_DIR", work_dir.as_posix()), "r", encoding="utf-8") as f:
            inputs = json.load(f)
        for x in inputs:
            if "generated_by" not in x:
                continue
            if target_inputs and x["name"] not in target_inputs:
                continue
            path = x["binary"].replace("$WORK_DIR", work_dir.as_posix())
            if not pl.Path(path).exists():
                missing.append((x["name"], path, x["generated_by"]))
    return missing


def message(missing: list[tuple[str, str, str]]) -> str:
    scripts = sorted({g for _, _, g in missing})
    lines = [f"unictest: {len(missing)} input(s) made by a script are missing, e.g. {missing[0][0]}: {missing[0][1]}"]
    lines += [f"  make them with: python {s}" for s in scripts]
    lines.append("  (or leave their group out with --target-group)")
    return "\n".join(lines)
