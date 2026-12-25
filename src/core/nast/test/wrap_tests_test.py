# nast_wrap_tests が、検査を値の変わらない形で包み、包めない物を理由つきで断ること。
# usage: wrap_tests_test.py <nast_wrap_tests> <testdata/tests>
import json
import pathlib
import subprocess
import sys
import tempfile

SOURCE = r'''
format S:
    k :u8
    match k:
        1 => v :i8
        2 => v :i16
        3 => w :u8

format M:
    k :u8
    match k:
        1 => v :i8
        2 => v :u64

fn twice(x :u16) -> u16:
    return x * 2

fn narrow(x :u4) -> u8:
    return u8(x)

test "S":
    s := S.decode("\x01\xff")
    s.v == -1
    (s.v) == -1
    u8(s.v) == 255
    available(s.v)
    !available(s.w)
    s.k == 1 && s.v < 0
    twice(s.k) == 2
    is_error(S.decode("\x02\xff"))
    !is_error(s)
    s.v + 1 == 0
    is_error(s) || s.v == 1
    s == S.decode("\x01\xff")
    narrow(s.k) == 1

test "M":
    M.decode("\x01\xff").v == -1
'''

# 検査 -> 包んだ後の検査 (無ければ、元の format をそのまま使う)
WRAPPED = [
    "i64(wrapped.v) == -1",
    "(i64(wrapped.v)) == -1",
    "u8(i64(wrapped.v)) == 255",
    # 元の parser が検査にするのは比較だけなので、比較にする
    "(available(wrapped.v)) == true",
    "(!available(wrapped.w)) == true",
    "wrapped.k == 1",
    "i64(wrapped.v) < 0",
    "twice(u16(wrapped.k)) == 2",
]
REFUSED = {
    "s.v + 1 == 0": "is used in a calculation",
    "is_error(s) || s.v == 1": "is_error() inside another expression",
    's == S.decode("\\x01\\xff")': "values of more than one decode",
    "narrow(s.k) == 1": "does not always fit in the type of the parameter",
    'M.decode("\\x01\\xff").v == -1': "no 64 bit integer type holds every case",
}


def run(tool, out, *files):
    r = subprocess.run([tool, "--out-dir", str(out), *map(str, files)], capture_output=True, text=True,
                       encoding="utf-8", stdin=subprocess.DEVNULL)
    if r.returncode != 0:
        sys.exit(f"exit {r.returncode}\n{r.stderr}")
    return json.loads((out / "wrapped.json").read_text(encoding="utf-8")), \
        json.loads((out / "inputs.json").read_text(encoding="utf-8")), r.stderr


def expect(what, got, want):
    if got != want:
        sys.exit(f"{what}\n  got:  {got}\n  want: {want}")


def main():
    tool, tests = sys.argv[1], pathlib.Path(sys.argv[2])
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        src = d / "in" / "s.bgn"
        src.parent.mkdir()
        src.write_text(SOURCE, encoding="utf-8")
        checks, inputs, err = run(tool, d / "out", src)
        lines = (d / "out" / "s.bgn").read_text(encoding="utf-8").split("\n")
        got = [lines[i + 1].strip() for i, l in enumerate(lines) if l.startswith("    wrapped :")]
        expect("wrapped checks", got, WRAPPED)
        expect("tests left in the output", [l for l in lines if l.startswith("test ")], [])
        refused = {c["check"]: c["reason"] for c in checks if c["reason"]}
        expect("refused checks", sorted(refused), sorted(REFUSED))
        for check, reason in REFUSED.items():
            if reason not in refused[check] or check not in err:
                sys.exit(f"{check}: the reason is not reported\n  got: {refused[check]}\n  stderr: {err}")
        by_name = [(i["format_name"], i["failure_case"], pathlib.Path(i["binary"]).read_bytes()) for i in inputs]
        expect("is_error inputs", [x for x in by_name if x[0] == "S"],
               [("S", True, b"\x02\xff"), ("S", False, b"\x01\xff")])

        # 例の file は、2 つの decode を比べる 4 件だけが包めない。
        checks, _, _ = run(tool, d / "examples", *sorted(tests.glob("*.bgn")))
        reasons = [c["reason"] for c in checks if c["reason"]]
        expect("examples", (len(checks), sorted(set(reasons)), len(reasons)),
               (42, ["values of more than one decode are used together"], 4))


main()
