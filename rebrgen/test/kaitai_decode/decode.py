"""Decodes inputs with the Python that ksc made from a .ksy, and compares every value with ebm2python.

Started by run.py: `python decode.py <job.json>`. Prints one JSON object for each input.
"""

import importlib
import io
import json
import math
import re
import sys

from kaitaistruct import KaitaiStream, KaitaiStruct

ABSENT = object()


def norm(name):
    return re.sub("[^a-z0-9]", "", name.lower())


# the names that ebm2python gives to the fields that the .bgn does not name (its test info)
UNNAMED = set()


def is_unnamed(name):
    return name in UNNAMED or re.fullmatch(r"field\d+", name) is not None


def ebm_names(obj):
    """The names of the fields of a value of ebm2python. An unnamed one holds an arm or a field without a name."""
    out = set()
    for name, value in vars(obj).items():
        if is_unnamed(name):
            if hasattr(value, "__dict__"):
                out |= ebm_names(value)
        elif not name.startswith("_"):
            out.add(name.removesuffix("_ebm"))
    return out


def python_letters(name):
    """The name in ebm2python: a letter that is not ASCII is u<hex> (名前 is u540du524d, ADR 0044)."""
    return "".join(c if c.isascii() else f"u{ord(c):x}" for c in name)


def ebm_get(obj, name):
    name = python_letters(name)
    for n in (name, name + "_ebm"):
        if n in vars(obj):
            return getattr(obj, n)
    # A name of an arm is a property, or a method that takes the state. Only the arm that was read is set.
    found = ABSENT
    for field, value in vars(obj).items():
        if is_unnamed(field) and hasattr(value, "__dict__"):
            inner = ebm_get(value, name)
            found = inner if inner is not ABSENT else found
    if found is ABSENT and any(hasattr(obj, n) for n in (name, name + "_ebm")):
        return None
    return found


class Compare:
    def __init__(self, types):
        self.types = {norm(k): v for k, v in types.items()}
        self.values = 0
        self.wrong = []

    def differ(self, at, got, want):
        self.wrong.append(f"{at}: {str(got)[:60]} in the .ksy, {str(want)[:60]} in ebm2python")

    def struct(self, got, want, at):
        t = self.types[norm(type(got).__name__)]
        seq = t.get("seq") or []
        attrs = [a for a in seq if "id" in a] + [dict(v, id=k) for k, v in (t.get("instances") or {}).items()]
        groups = {}  # the name in the .bgn -> the values under every name it has in the .ksy
        for a in attrs:
            if "-orig-id" in a:
                groups.setdefault(a["-orig-id"], []).append(getattr(got, a["id"], None))
        # Not in the .ksy, and empty in ebm2python: an empty array in front of a string that ends
        # it, and an array that is not read because of a `return` before it.
        optional = {a.get("-orig-id") for a in seq if a.get("repeat") == "until" or "if" in a}
        for name, values in groups.items():
            expected = ebm_get(want, name)
            values = [v for v in values if v is not None]
            if expected is ABSENT:
                if values:
                    self.differ(f"{at}.{name}", values[0], "nothing")
            elif not values:
                if expected is not None and not (name in optional and isinstance(expected, (list, bytes, bytearray)) and len(expected) == 0):
                    self.differ(f"{at}.{name}", "nothing", expected)
            for v in values if expected is not ABSENT else []:
                self.value(v, expected, f"{at}.{name}")
        for name in ebm_names(want) - {python_letters(g) for g in groups}:
            self.differ(f"{at}.{name}", "no such field", ebm_get(want, name))

    def value(self, got, want, at):
        if isinstance(got, KaitaiStruct):
            if "-orig-id" not in self.types[norm(type(got).__name__)]:  # a type that only holds an array
                return self.value(got.items, want, at)
            if not hasattr(want, "__dict__"):
                return self.differ(at, "a struct", want)
            return self.struct(got, want, at)
        got = list(got) if isinstance(got, (bytes, bytearray)) else got
        want = list(want) if isinstance(want, (bytes, bytearray)) else want
        if isinstance(got, list) and isinstance(want, list):
            if len(got) != len(want):
                return self.differ(at, f"{len(got)} elements", f"{len(want)} elements")
            self.values += not got
            for i, (g, w) in enumerate(zip(got, want)):
                self.value(g, w, f"{at}[{i}]")
            return None
        self.values += 1
        both_nan = isinstance(got, float) and isinstance(want, float) and math.isnan(got) and math.isnan(want)
        if got != want and not both_nan:
            self.differ(at, got, want)
        return None


def plain(value, types):
    """The value in a form that is the same in decode.rb."""
    if isinstance(value, KaitaiStruct):
        t = types[norm(type(value).__name__)]
        names = [a["id"] for a in t.get("seq") or [] if "id" in a] + list(t.get("instances") or {})
        return {n: plain(getattr(value, n, None), types) for n in names}
    if isinstance(value, (bytes, bytearray)):
        return list(value)
    if isinstance(value, list):
        return [plain(v, types) for v in value]
    if isinstance(value, float):
        return "nan" if math.isnan(value) else value
    if isinstance(value, bool) or value is None:
        return value
    return str(int(value))


def main():
    with open(sys.argv[1]) as f:
        job = json.load(f)
    UNNAMED.update(job.get("unnamed", []))
    sys.path[:0] = [job["ksy_dir"], job["ebm_dir"]]
    sys.setrecursionlimit(5000)
    ebm = importlib.import_module(job["ebm_module"])
    reader = getattr(importlib.import_module(job["id"]), job["class"])
    params = [b"" if p == "" else p for p in job["params"]]
    for item in job["inputs"]:
        with open(item["file"], "rb") as f:
            data = f.read()
        want, want_error, got_error, dump = getattr(ebm, job.get("type_names", {}).get(job["format"], job["format"]))(), None, None, None
        compare = Compare(job["types"])
        try:
            want.decode(io.BytesIO(data))
        except Exception as e:
            want_error = f"{type(e).__name__} {e}"[:120]
        try:
            got = reader(*params, KaitaiStream(io.BytesIO(data)))
            dump = plain(got, compare.types)
            if want_error is None:
                compare.struct(got, want, job["format"])
        except Exception as e:
            got_error = f"{type(e).__name__} {e}"[:160]
        print(json.dumps({"name": item["name"], "ebm": want_error, "ksy": got_error, "values": compare.values, "wrong": compare.wrong[:4], "dump": dump}), flush=True)


if __name__ == "__main__":
    main()
