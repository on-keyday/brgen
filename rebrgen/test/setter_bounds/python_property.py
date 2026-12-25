#!/usr/bin/env python3
"""Checks the Python setters written as `@<name>.setter`.

Such a setter is called by an assignment, which drops what it returns, so a value
that cannot be set raises ValueError (naming the field and the reason) instead of
returning False. This generates union.bgn and assigns each field of the union in
the branch that uses it and in one that does not.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/setter_bounds/python_property.py
"""

import os
import pathlib as pl
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent

DRIVER = """
import io
import probe

fails = 0
def t(name, tag, set_, want_error):
    global fails
    w = probe.W()
    w.tag = tag
    try:
        set_(w)
        got = None
    except ValueError as e:
        got = str(e)
    good = (got is None) if want_error is None else (got is not None and got.startswith(want_error))
    fails += not good
    print(f"{name:28} {got!r:90} {'PASS' if good else 'FAIL'}")
    return w

w = t("d in its branch", 1, lambda w: setattr(w, "d", bytearray(3)), None)
assert w.len == 3 and w.d == bytearray(3)
t("d too long", 1, lambda w: setattr(w, "d", bytearray(256)), "d: its length")
t("d in another branch", 2, lambda w: setattr(w, "d", bytearray(3)), "d: it is not used")
w = t("e in its branch", 2, lambda w: setattr(w, "e", 7), None)
assert w.e == 7
t("e in another branch", 1, lambda w: setattr(w, "e", 7), "e: it is not used")
t("e with no branch", 0, lambda w: setattr(w, "e", 7), "e: it is not used")
# a refused value leaves the format as it was: the member of the union is not made again
w = t("e in its branch, again", 2, lambda w: setattr(w, "e", 7), None)
members = lambda w: [v for v in vars(w).values() if type(v).__qualname__.startswith("W.")]  # the member of the union
before = members(w)
w.tag = 1
try:
    w.d = bytearray(256)
except ValueError:
    pass
after = members(w)
good = w.len == 0 and len(before) == 1 and len(after) == 1 and after[0] is before[0]
fails += not good
print(f"{'d too long changes nothing':28} {'':90} {'PASS' if good else 'FAIL'}")
# decode and encode do not go through the setters that raise
w = probe.W()
w.decode(io.BytesIO(bytes([1, 2, 0xAA, 0xBB])))
out = io.BytesIO()
w.encode(out)
good = out.getvalue() == bytes([1, 2, 0xAA, 0xBB])
fails += not good
print(f"{'decode and encode':28} {out.getvalue().hex():90} {'PASS' if good else 'FAIL'}")
print(f"fails={fails}")
raise SystemExit(fails != 0)
"""


def main() -> int:
    env = {**os.environ, "LD_LIBRARY_PATH": os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))}
    with tempfile.TemporaryDirectory(prefix="python_property_") as work:
        work = pl.Path(work)
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", HERE / "union.bgn", "-o", work / "probe.ebm"], check=True, capture_output=True, env=env)
        code = sp.run([WORK_DIR / "tool" / "ebm2python", "-i", work / "probe.ebm"], check=True, capture_output=True, env=env).stdout
        (work / "probe.py").write_bytes(code)
        (work / "main.py").write_text(DRIVER)
        return sp.run([sys.executable, work / "main.py"], cwd=work).returncode


if __name__ == "__main__":
    sys.exit(main())
