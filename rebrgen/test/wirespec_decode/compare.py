"""Compares the values that the C of wirespec read with those of ebm2python.

Started by run.py: `python compare.py <job.json>`. Prints one JSON object for each input.
"""

import importlib
import io
import json
import re
import sys

UNNAMED = set()  # the names that ebm2python gives to the fields that the .bgn does not name


def norm(path):
    """Opened formats are written h_x in the .wspec, the others h.x."""
    return re.sub(r"[^a-z0-9\[\]#]", "", path.lower())


def is_unnamed(name):
    return name in UNNAMED or re.fullmatch(r"field\d+", name) is not None


def flatten(obj, path, out, unnamed):
    """Every number in a value of ebm2python, by its path. What was not read is not there."""
    for name, value in vars(obj).items():
        if name.startswith("_"):
            continue
        if not is_unnamed(name):
            leaf(value, path + name.removesuffix("_ebm"), out, unnamed)
        elif hasattr(value, "__dict__"):
            flatten(value, path, out, unnamed)  # an arm, or a field without a name
        elif value is not None:
            one = {}
            leaf(value, "", one, unnamed)
            unnamed.append(one)


def leaf(value, path, out, unnamed):
    if value is None:
        return
    if isinstance(value, (bytes, bytearray, list, tuple)):
        out[path + "#"] = len(value)
        for i, v in enumerate(value):
            leaf(v, f"{path}[{i}]", out, unnamed)
    elif isinstance(value, str):
        leaf(value.encode("utf-8", "surrogateescape"), path, out, unnamed)
    elif hasattr(value, "__dict__") and not isinstance(value, int):
        flatten(value, path + ".", out, unnamed)
    else:
        out[path] = int(value)


def names_in_bgn(path):
    """The paths in the .bgn that one in the .wspec can stand for: nast2wirespec puts packets of its own in."""
    path = re.sub(r"\w+~([^~]*)~", r"\1", path)
    yield path
    kept = ".".join(p for p in path.split(".") if not p.endswith("_bits"))
    yield kept
    # the only field of a packet for an element or for the rest of the input is `value`
    kept = re.sub(r"\.value(?=$|[\[#])", "", kept)
    yield kept
    # a value that fills a range is an array of one
    yield re.sub(r"\[0\]\.", ".", kept)
    # a format in a field without a name
    yield re.sub(r"(^|\.)unnamed\d+\.", r"\1", kept)


OWN = re.compile(r"(^|\.)(sep|unnamed|magic)\d*$|_(word|part)\d*$")


def text_of(got, path, size):
    """A string that the .bgn has as a type is integers of up to 4 bytes in the .wspec: x, or x_0, x_1, .."""
    names = {norm(next(names_in_bgn(p))): (p, v) for p, v in got}
    parts = [names.get(norm(path))] if size <= 4 else [names.get(norm(f"{path}_{i}")) for i in range((size + 3) // 4)]
    if size == 0 or None in parts:
        return None, []
    return b"".join(v.to_bytes(min(4, size - 4 * i), "big") for i, (_, v) in enumerate(parts)), [p for p, _ in parts]


def compare(got, want):
    """[what differs], how many values were the same"""
    wrong, same = [], 0
    names = {}
    for path, value in got:
        for rank, other in enumerate(names_in_bgn(path)):
            names.setdefault(norm(other), []).append((rank, path, value))
    used = set()
    for path, value in want.items():
        found = sorted(names.get(norm(path), []))
        if not found and path.endswith("#"):
            text, parts = text_of(got, path[:-1], value)
            if text is not None and all(want[f"{path[:-1]}[{i}]"] == b for i, b in enumerate(text)):
                used.update(parts)
                same += value
                continue
        if not found and re.search(r"\[\d+\]$", path) and text_of(got, path[:path.rindex("[")], want[path[:path.rindex("[")] + "#"])[0] is not None:
            continue  # compared above
        if any(v == value for _, _, v in found):
            used.update(p for _, p, _ in found)
            same += 1
        elif found:
            used.update(p for _, p, _ in found)
            wrong.append(f"{path}: {found[0][2]} ({found[0][1]}), {value} in ebm2python")
        elif not (path.endswith("#") and value == 0):  # an array that is not read is empty in ebm2python
            wrong.append(f"{path}: nothing, {value} in ebm2python")
    for path, value in got:
        # a `let`, and the count of an array, is 0 when its condition is false
        if path in used or value == 0 or OWN.search(re.sub(r"\[\d+\]|#|\.value(?=$|[\[#])", "", path)):
            continue
        if path.endswith("#") and value == 1 and any(p.startswith(path[:-1] + "[0].") for p in used):
            continue  # one value that fills a range
        wrong.append(f"{path}: {value}, nothing in ebm2python")
    return wrong, same


def main():
    with open(sys.argv[1]) as f:
        job = json.load(f)
    UNNAMED.update(job["unnamed"])
    sys.path.insert(0, job["ebm_dir"])
    sys.setrecursionlimit(5000)
    ebm = importlib.import_module(job["ebm_module"])
    for item in job["inputs"]:
        with open(item["file"], "rb") as f:
            stream = io.BytesIO(f.read())
        value, error = getattr(ebm, job["type_names"].get(job["format"], job["format"]))(), None
        try:
            value.decode(stream)
            if stream.read(1):
                error = "bytes left"
        except Exception as e:
            error = f"{type(e).__name__} {e}"[:160]
        want, unnamed, wrong, same = {}, [], [], 0
        if error is None and item["values"] is not None:
            flatten(value, "", want, unnamed)
            wrong, same = compare(item["values"], want)
        print(json.dumps({"ebm": error, "same": same, "wrong": wrong, "unnamed": len(unnamed)}), flush=True)


if __name__ == "__main__":
    main()
