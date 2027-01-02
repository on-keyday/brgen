# Driver of the cross language test for ebm2python. See ../README.md for the protocol.
import dataclasses
import enum
import importlib.util
import io
import json
import os
import re
import struct
import sys

# These, a BgnError and an Exception that is of no other class come from an explicit check in the
# generated code. Any other exception type (TypeError, IndexError, ...) is reported as a crash.
EXPLICIT = (EOFError, AssertionError)
ANONYMOUS = re.compile(r"^field\d+$")


def is_crash(e):
    # every generated module has a BgnError of its own
    return not (type(e) is Exception or isinstance(e, EXPLICIT) or any(c.__name__ == "BgnError" for c in type(e).__mro__))


def dump(v):
    if isinstance(v, enum.Enum):
        return dump(v.value)
    if isinstance(v, bool):
        return int(v)
    if isinstance(v, int):
        return v
    if isinstance(v, float):
        return "f:" + struct.pack(">d", v).hex() if v == v else "f:nan"
    if isinstance(v, str):
        return list(v.encode("utf-8"))
    if isinstance(v, (bytes, bytearray, memoryview, list, tuple)):
        return [dump(x) for x in v]
    if dataclasses.is_dataclass(v):
        out = {}
        for name, x in vars(v).items():
            if x is None:
                continue
            if ANONYMOUS.match(name) and dataclasses.is_dataclass(x):
                out.update(dump(x))
            else:
                out[name] = dump(x)
        return out
    return "unknown:" + type(v).__name__


# --reuse: one object for all inputs of a format
REUSE = "EBM_CROSS_REUSE" in os.environ
reused = {}


def run(cls, data):
    res = {}
    r = io.BytesIO(data)
    target = reused.setdefault(cls, cls()) if REUSE else cls()
    try:
        target.decode(r)
    except Exception as e:
        return {"s": "decode", "e": f"{type(e).__name__}: {e}", "c": is_crash(e)}
    res["n"] = r.tell()
    res["v"] = dump(target)
    w = io.BytesIO()
    try:
        target.encode(w)
    except Exception as e:
        res.update(s="encode", e=f"{type(e).__name__}: {e}", c=is_crash(e))
        return res
    res.update(s="ok", o=w.getvalue().hex())
    return res


def main():
    generated, cases, start = sys.argv[1], sys.argv[2], int(sys.argv[3])
    spec = importlib.util.spec_from_file_location("generated", generated)
    mod = importlib.util.module_from_spec(spec)
    sys.modules["generated"] = mod
    spec.loader.exec_module(mod)
    # a format has another name in the code when the .bgn name is not one of Python (データ is
    # u30c7u30fcu30bf, ADR 0044): test_info.json next to the generated file has the names
    info = os.path.join(os.path.dirname(generated), "test_info.json")
    names = {}
    if os.path.exists(info):
        with open(info, encoding="utf-8") as f:
            names = json.load(f).get("type_names", {})
    with open(cases) as f:
        for i, line in enumerate(f):
            if i < start:
                continue
            fmt, hexa = line.rstrip("\n").split("\t")
            res = run(getattr(mod, names.get(fmt, fmt)), bytes.fromhex(hexa))
            res["i"] = i
            print(json.dumps(res), flush=True)


main()
