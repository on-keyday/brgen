#!/usr/bin/env python3
"""意味の決まった書き方を、nast2go / nast2ts の値で確かめる。

    python decided_values_test.py go <nast2go> <decided_values.bgn>
    python decided_values_test.py ts <nast2ts> <decided_values.bgn>

確かめること:
  受け入れ  配列の期待値は全部の要素が満たす。`K ::= -2` は符号付き。`u8(-2)` は 254。
            半端な幅の cast / `!` / `-` はその幅で折り返す。文字列の定数。大きすぎる長さは error
            値の分かっている定数どうしの比較は値で比べる
            条件が定数の if / match の定数は、選ばれた腕の値。どの腕も選ばれなければ error
  断る      符号なしの値と負の値の比較、符号なしの変数・引数・戻り値に入れる負の定数、戻り値の型の無い fn の `return 値` は生成時の error。
            bool でない値を返す fn の中の、式だけの文
"""
import pathlib
import subprocess
import sys
import tempfile

import bit_values_test

# (format, 受け入れる byte 列, 断る byte 列)
CASES = [
    ("AllSame", ["050505"], ["050506", "040505", "050405"]),
    ("AllOfList", ["00ff00", "000000", "ffffff"], ["00ff01", "01ffff", "0001ff"]),
    ("AllInRange", ["010203", "030303"], ["010204", "000102"]),
    ("AllWide", ["01020102"], ["01020103", "02010102"]),
    ("WholeString", ["616263646566"], ["616263656566", "616263646567", "616161616566"]),
    ("UnnamedEach", ["05050003000309"], ["05060003000309", "05050003000409"]),
    ("OpenEnum", ["000000000000000107"], ["010000000000000107", "000000010000000107", "000000000000000207"]),
    ("ConstI8", ["fe"], ["02", "ff"]),
    ("ConstI16", ["fffe"], ["00fe", "0002"]),
    ("ConstBig", ["fed4"], ["012c"]),
    ("ConstI64", ["fffffffffffffffe"], ["0000000000000002", "00000000fffffffe"]),
    ("LiteralI8", ["fe"], ["02"]),
    ("LiteralI64", ["fffffffffffffffe"], ["0000000000000002"]),
    ("LessI8", ["fd", "80"], ["fe", "00", "7f"]),
    ("FieldI8", ["fe"], ["02"]),
    ("CastLiteral", ["fe"], ["02", "ff"]),
    ("CastConst", ["fe"], ["02", "ff"]),
    ("CastSigned", ["c8"], ["38"]),
    ("LocalConst", ["fe012c"], ["02012c", "fe002c"]),
    ("LocalWrap", ["ff00"], ["0100", "ff01"]),
    ("FromFn", ["fffffffe"], ["00000002"]),
    ("NarrowCast", ["f101", "0f0f"], ["f1f1", "1010"]),
    ("NarrowSigned", ["0fff", "f8f8", "f707"], ["0f0f"]),
    ("NarrowUnary", ["0f00", "5a1f", "f088"], ["0e00", "5a11"]),
    ("NarrowEnum", ["1e", "e1"], ["11"]),
    ("StringConst", ["ff800000"], ["ff80ff80", "ff000000"]),
    ("SameBytes", ["0201020102", "00"], ["0201020103", "02010201"]),
    ("HexEscape", ["346162006162"], ["346162ab6162", "34ab00006162"]),
    ("ConstCompare", ["01"], []),
    ("ConstArms", ["140510fe"], ["0a0510fe", "1e0510fe", "140910fe", "140510fc", "140508fe", "140501fe"]),
    ("LoopStep", ["04000500"], ["05000500", "04090109"]),
    ("StoreCast", ["fefe"], ["fdfd"]),
    ("LongU32", ["0000000100ff"], ["ffffffff00ff", "8000000100ff"]),
    ("LongU64", ["000000000000000100ff"], ["800000000000000100ff", "ffffffffffffffff00ff"]),
    ("LongFormats", ["000000000000000100ff"], ["800000000000000100ff", "ffffffffffffffff00ff"]),
]

NEGATIVE = "an unsigned value (u8) cannot be compared with the negative value "
STORED = "the negative value {} cannot be stored in {}"
# (`x :u8` の後の行、行、error の一部)
REJECTED = [(f"format A:\n    x :u8\n    {line}\n", 3 + extra, NEGATIVE + value) for line, extra, value in [
    ("x == K", 0, "-2; write u8(-2) to compare with 254"),
    ("x == -2", 0, "-2"),
    ("-1 == x", 0, "-1; write u8(-1) to compare with 255"),
    ("x < -1", 0, "-1"),
    ("x != -2..=3", 0, "-2"),
    ("match x:\n        -2 => ..\n        .. => ..", 1, "-2"),
    ("match x:\n        1, -3 => ..\n        .. => ..", 1, "-3"),
    ("y :u8(-2)", 0, "-2"),
    ("y :[2]u8(0,-4)", 0, "-4"),
]] + [(f"fn f(p :u8) -> u8:\n    return p\nformat A:\n    x :u8\n    a := x\n    {line}\n", 6 + extra, STORED.format(value, to)) for line, extra, value, to in [
    ("a = -2", 0, "-2", "a (u8); write u8(-2) to store 254"),
    ("a = K", 0, "-2", "a (u8)"),
    ("a = x == 1 ? 3 : -1", 0, "-1", "a (u8); write u8(-1) to store 255"),
    ("f(-2) == 254", 0, "-2", "argument p of fn f (u8); write u8(-2) to store 254"),
    ("f(K) == 254", 0, "-2", "argument p of fn f (u8)"),
    ("fn m(q :u16) -> u16:\n        return q\n    m(-3) == 1", 2, "-3", "argument q of fn m (u16); write u16(-3) to store 65533"),
]] + [
    ("K ::= 3\nN ::= if K == 3:\n    -2\nelse:\n    -4\nformat A:\n    x :u8\n    x == N\n", 8, NEGATIVE + "-2"),
    ("fn f() -> u8:\n    return -2\nformat A:\n    x :u8\n    x == f()\n", 2,
     STORED.format("-2", "the return value of fn f (u8); write u8(-2) to store 254")),
    ("fn f(x :u8):\n    return x\nformat A:\n    x :u8\n", 2,
     "fn f returns a value but has no return type; write the type after the parameters, like `fn f(...) -> u8:`"),
    ("format A:\n    x :u8\n    fn g():\n        return x == 1\n", 4, "like `fn g(...) -> bool:`"),
] + [(f"format A:\n    s :i32\n    w :u64\n    h :u16\n    r :u32\n    f :f32\n    {line}\n", 7, why) for line, why in [
    ("f32.from_bits(s) == f", "f32.from_bits() takes an unsigned integer of 32 bits but got i32; write f32.from_bits(u32(s))"),
    ("f32.from_bits(w) == f", "but got u64; write f32.from_bits(u32(w))"),
    ("f32.from_bits(h) == f", "but got u16; write f32.from_bits(u32(h))"),
    ("f32.from_bits(f) == f", "f32.from_bits() takes an unsigned integer of 32 bits but got float type"),
    ("f32.from_bits(0x100000000) == f", "f32.from_bits() takes a value of 32 bits, and 4294967296 does not fit"),
    ("f16.from_bits(0x10000) != f16(f)", "f16.from_bits() takes a value of 16 bits, and 65536 does not fit"),
    ("f32.from_bits(-1) == f", "f32.from_bits() takes a value of 32 bits, and -1 does not fit"),
    ("fl32.from_bits(r) == f", "the bits of a value have no byte order; write f32.from_bits(r)"),
    ("fb32.from_bits(r) == f", "the bits of a value have no byte order; write f32.from_bits(r)"),
    ("f32.from_bits() == f", "from_bits expects 1 argument but got 0"),
    ("f32.from_bits(r, r) == f", "from_bits expects 1 argument but got 2"),
    ("f.to_bits(1) == r", "to_bits expects no argument but got 1"),
]]
ACCEPTED = "format A:\n    x :i8\n    x == -1\n    fn f():\n        return\n    fn g() -> i8:\n        return -1\n"


SKIPPED_CONSTS = """\
A ::= B
B ::= C
C ::= B
Fine ::= 3
format UsesSkipped:
    x :u8
    x == A
format UsesFine:
    x :u8
    x == Fine
fn nonzero(x :u8) -> u8:
    x != 0
    return x
CanFail ::= nonzero(1)
format UsesCanFail:
    x :u8
    x == CanFail
NoArm ::= match Fine:
    1 => 1
    2 => 2
format UsesNoArm:
    x :u8
    x == NoArm
"""


def check_skipped_consts(tool):
    # 出せない定数と、それを使う物は、どちらも理由を言って飛ばす。使わない物は出る
    with tempfile.TemporaryDirectory() as d:
        source = pathlib.Path(d) / "a.bgn"
        source.write_text(SKIPPED_CONSTS)
        r = subprocess.run([str(tool), "-i", str(source)], capture_output=True, text=True)
    got = {l.split("skipped ")[1].split(":")[0] for l in r.stderr.splitlines() if "skipped " in l}
    problems = [] if got == {"constant A", "constant B", "constant C", "UsesSkipped", "constant CanFail", "UsesCanFail", "constant NoArm", "UsesNoArm"} else [f"skipped {sorted(got)}"]
    if "UsesFine" not in r.stdout:
        problems.append("UsesFine is missing")
    return problems


SUBRANGE_ARGS = """\
format In:
    v :u8
format Offset:
    n :u8
    v :In(input = input.subrange(1, n))
format Three:
    n :u8
    v :In(input = input.subrange(n, 1, 2))
format Fine:
    n :u8
    v :In(input = input.subrange(n))
"""


def check_subrange_args(tool):
    # 引数が多すぎる物は出さない。offset の付いた物は出し、書けないことを言う
    with tempfile.TemporaryDirectory() as d:
        source = pathlib.Path(d) / "a.bgn"
        source.write_text(SUBRANGE_ARGS)
        r = subprocess.run([str(tool), "-i", str(source)], capture_output=True, text=True)
    problems = []
    for text in ["encoding Offset always fails at a field that is read at an offset: v", "skipped Three: 8:5: input.subrange takes 1 or 2 arguments, got 3"]:
        if text not in r.stderr:
            problems.append(f"want {text!r}, got {r.stderr}")
    if "skipped Fine" in r.stderr or "skipped Offset" in r.stderr or "Fine" not in r.stdout:
        problems.append(f"Fine is missing: {r.stderr}")
    return problems


def check_values(lang, tool, source):
    cases, want = [], []
    for name, good, bad in CASES:
        for data in good + bad:
            cases.append({"format": name, "data": data, "value": {}})
            want.append(data in good)
    results = bit_values_test.execute(lang, tool, source, cases, sorted({c["format"] for c in cases}), set())
    problems = []
    for c, ok, r in zip(cases, want, results, strict=True):
        if ok and (r["DecodeError"] or r["EncodeError"] or r["Encoded"] != c["data"]):
            problems.append(f"{c['format']} {c['data']}: {r}")
        if not ok and not r["DecodeError"]:
            problems.append(f"{c['format']} {c['data']}: accepted")
    return len(cases), problems


def check_rejected(tool):
    problems = []
    with tempfile.TemporaryDirectory() as d:
        source = pathlib.Path(d) / "a.bgn"

        def run(text):
            source.write_text("K ::= -2\n" + text)
            return subprocess.run([str(tool), "-i", str(source)], capture_output=True, text=True)

        for text, line, message in REJECTED:
            r = run(text)
            if r.returncode == 0 or message not in r.stderr or f"a.bgn:{line + 1}:" not in r.stderr:
                problems.append(f"{text!r}: want line {line + 1} {message!r}, got {r.returncode} {r.stderr}")
        # 検査のある fn は、bool を返す物の他は失敗しうる。理由を伝える (ADR 0057)
        for ret, value, fails in [("u8", "x", True), ("bool", "true", False)]:
            r = run(f"fn f(x :u8) -> {ret}:\n    x == 1\n    return {value}\nformat A:\n    x :u8\n    f(x) == {value}\n")
            if r.returncode or "skipped" in r.stderr or ("fn f can fail: a check at 3:7" in r.stderr) != fails:
                problems.append(f"fn returning {ret} with a check: {r.returncode} {r.stderr}")
        r = run(ACCEPTED)
        if r.returncode or r.stderr:
            problems.append(f"{ACCEPTED!r}: {r.returncode} {r.stderr}")
    return problems


def main():
    lang = sys.argv[1]
    tool, source = (pathlib.Path(p).resolve() for p in sys.argv[2:4])
    count, problems = check_values(lang, tool, source)
    problems += check_rejected(tool) + check_skipped_consts(tool) + check_subrange_args(tool)
    for p in problems:
        print(p)
    print(f"{lang}: {count} inputs, {len(REJECTED)} rejected sources, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
