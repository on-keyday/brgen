#!/usr/bin/env python3
"""言語内テスト (`test "名前":`) と nast2go --test-output を確かめる。

    python in_language_test.py <nast2go> <testdata/tests>

確かめること:
  成功    testdata/tests の全部の test が Go で通る (同じ package に全部置いて動かす)
  不変    普通の出力は --test-output の有無でも、test の有無でも 1 字も変わらない
  失敗    わざと違う期待値が、.bgn の行番号つきで失敗になる
  断る    決まりに反する書き方が、行番号と理由のある error になる
  非予約  test / decode / is_error は名前として使える
"""
import json
import pathlib
import re
import subprocess
import sys
import tempfile

FORMATS = """format K:
    x :u8
    data :[2]u8
format L:
    x :u8
format Skipped:
    k :u8
    input.backward()
format Bits:
    a :u1
    b :u1
format HasBits:
    bits :Bits
    rest :u6
state S:
    n :u8
s :S
format NeedsState:
    x :[s.n]u8
fn twice(x :u8) -> u8:
    return x * 2
"""

# (本体, 失敗する行 (本体の中で 1 から)、出力に含まれる文)。行が None なら通る。
FAILURES = [
    ('r := K.decode("\\x01\\x02\\x03")\nr.x == 1\nr.x == 9\ntwice(r.x) == 3', {3: "r.x = 1", 4: "twice(r.x) = 2"}),
    ('r := K.decode("\\x01")\nis_error(r)\nr.x == 1\nr.x == 2', {3: "decoding failed"}),  # 使った所で test が終わる
    ('r := K.decode("\\x01\\x02\\x03")\nis_error(r)', {2: "is_error(r)"}),
    ('r := K.decode("\\x01\\x02\\x03")\nr.data == "\\x02\\x04"', {2: "r.data = [2 3]"}),
    ('a := K.decode("\\x01\\x02\\x03")\nb := K.decode("\\x01\\x02\\x04")\na.x == b.x\na == b', {4: "a == b"}),
    ('a := K.decode("")\nis_error(a) || a.x == 1\n!is_error(a) && a.x == 1', {3: "!is_error(a) && a.x == 1"}),
    ('a := K.decode("")\nb := a\nis_error(b)', {}),
    ('b := "\\x01\\x02\\x03"\n(K.decode(b)).x == 1\nr := K.decode(b)\nL.decode(r.data).x == 2', {4: "decoding failed: 1 byte(s) left over"}),
    ('r := K.decode("\\x01\\x02\\x03\\x04\\x05")\nis_error(r)\nr.x == 1', {3: "decoding failed: 2 byte(s) left over"}),
    ('is_error(Skipped.decode(""))', {0: "this test could not be generated: uses Skipped, which was skipped"}),
    ('is_error(Bits.decode("\\x80"))', {0: "Bits is 2 bits wide, so it cannot be read or written on its own"}),
    ('r := HasBits.decode("\\x83")\nr.bits.a == 1\nr.bits.b == 0\nr.rest == 3', {}),
    ('a := 1\na := 2\na == 2', {0: "variable a is defined more than once"}),
]

T = 'test "t":\n    '
# (FORMATS に続ける文, 続きの中の行, error の一部)
REJECTED = [
    (T + 'is_error(L.decode("x"))\ntest "t":\n    true', 3, 'test "t" is defined more than once'),
    ('format F:\n    x :u8\n    is_error(L.decode("x"))', 3, "can be used only in a test"),
    ('fn f() -> bool:\n    r := L.decode("x")\n    return is_error(r)', 2, "can be used only in a test"),
    ('v ::= L.decode("x")', 1, "can be used only in a test"),
    (T + 'v ::= L.decode("x")\n    v.x == 1', 2, "only in a variable defined with `:=`"),
    (T + 'twice(L.decode("x")) == 2', 2, "only in a variable defined with `:=`"),
    (T + 'L.decode(L.decode("x")).x == 2', 2, "only in a variable defined with `:=`"),
    (T + 'r := L.decode("x")\n    r = L.decode("y")', 3, "only variable definitions and checks"),
    (T + 'L.decode("x")', 2, "a check in a test must be a boolean expression"),
    (T + 'x :u8', 2, "only variable definitions and checks"),
    (T + 'if true:\n        true', 2, "only variable definitions and checks"),
    (T + 'twice(1)', 2, "a check in a test must be a boolean expression"),
    (T + 'r := L.decode("x")\n    r.y == 1', 3, "cannot determine the type"),
    (T + 'q.y == 1', 2, "`q` is not defined"),
    (T + 'is_error(1)', 2, "must be a value that may fail"),
    (T + 'is_error()', 2, "takes exactly one argument"),
    (T + 'is_error(L.decode())', 2, "takes exactly one argument"),
    (T + 'is_error(L.decode(1))', 2, "must be bytes"),
    (T + 'is_error(S.decode("x"))', 2, "needs the name of a format"),
    (T + 'is_error(NeedsState.decode("x"))', 2, "needs the state variable `s`"),
    (T + 'input.get(u8) == 1', 2, "input / output cannot be used in a test"),
    (T + 's.n == 1', 2, "a state variable cannot be used in a test"),
]

NOT_RESERVED = """test :K
format K:
    test :u8
    is_error :u8
    fn decode():
        test = input.get(u8)
        is_error = input.get(u8)
format D:
    decode :u8
fn is_error(x :u8) -> bool:
    return x == 1
fn test(x :u8) -> u8:
    return x
"""


def generate(tool, source, out, test_out=None):
    cmd = [str(tool), "-i", str(source), "-o", str(out)] + (["--test-output", str(test_out)] if test_out else [])
    r = subprocess.run(cmd, capture_output=True, text=True)
    return r.returncode, r.stderr


def go_test(package):
    """subtest の名前 -> (結果, 出力)。"""
    r = subprocess.run(["go", "test", "-json", "."], cwd=package, capture_output=True, text=True)
    results, output = {}, {}
    for line in r.stdout.splitlines():
        e = json.loads(line)
        name = e.get("Test", "")
        if e["Action"] == "output":
            output[name] = output.get(name, "") + e["Output"]
        elif e["Action"] in ("pass", "fail"):
            results[name] = e["Action"]
    if not any("/" in n for n in results):
        raise SystemExit(f"go test did not run: {r.stdout}{r.stderr}")
    return {n: (v, output.get(n, "")) for n, v in results.items() if "/" in n}


def check_passing(tool, directory, tmp):
    problems, expected = [], 0
    (tmp / "go.mod").write_text("module passing\n\ngo 1.21\n")
    for source in sorted(directory.glob("*.bgn")):
        text = source.read_text()
        expected += len(re.findall(r'^test "', text, re.M))
        code, err = generate(tool, source, tmp / f"{source.stem}.go", tmp / f"{source.stem}_test.go")
        if code or err:
            problems.append(f"{source.name}: {code} {err}")
            continue
        # test を消した入力 (test はどれも末尾にある)
        plain = tmp / source.name
        plain.write_text(text[: re.search(r'^test "', text, re.M).start()])
        for what, src in (("without --test-output", source), ("without test blocks", plain)):
            code, err = generate(tool, src, tmp / "other.txt")
            if (tmp / "other.txt").read_bytes() != (tmp / f"{source.stem}.go").read_bytes():
                problems.append(f"{source.name}: the output {what} is different")
            if src is source and "test block(s) not generated" not in err:
                problems.append(f"{source.name}: the ignored tests are not reported: {err!r}")
    results = go_test(tmp)
    problems += [f"{n}: {out}" for n, (r, out) in results.items() if r != "pass"]
    if len(results) != expected:
        problems.append(f"{expected} tests written, {len(results)} run")
    return expected, problems


def check_failing(tool, tmp):
    problems = []
    (tmp / "go.mod").write_text("module failing\n\ngo 1.21\n")
    text, starts = FORMATS, []
    for i, (body, _) in enumerate(FAILURES):
        starts.append(text.count("\n") + 1)
        text += f'test "case{i}":\n' + "".join(f"    {line}\n" for line in body.split("\n"))
    (tmp / "failing.bgn").write_text(text)
    code, err = generate(tool, tmp / "failing.bgn", tmp / "x.go", tmp / "x_test.go")
    if code:
        return [err]
    results = go_test(tmp)
    for i, (_, lines) in enumerate(FAILURES):
        result, output = results[f"TestFailing/case{i}"]
        reported = {int(n) - starts[i] for n in re.findall(r"failing\.bgn:(\d+):? ", output)}
        if reported != set(lines) or (result == "fail") != bool(lines) or any(w not in output for w in lines.values()):
            problems.append(f"case{i}: expected {lines}, got {result} {sorted(reported)}\n{output}")
    return problems


def check_rejected(tool, tmp):
    problems = []
    before = FORMATS.count("\n")
    source = tmp / "rejected.bgn"
    for text, line, message in REJECTED:
        source.write_text(FORMATS + text + "\n")
        code, err = generate(tool, source, tmp / "out.go", tmp / "out_test.go")
        where = f"rejected.bgn:{before + line}:"
        if code == 0 or message not in err or where not in err:
            problems.append(f"{text!r}: want {where} {message!r}, got {code} {err}")
    source.write_text(NOT_RESERVED)
    code, err = generate(tool, source, tmp / "out.go")
    if code or err:
        problems.append(f"names that are not reserved: {code} {err}")
    return problems


def main():
    tool, directory = (pathlib.Path(p).resolve() for p in sys.argv[1:3])
    with tempfile.TemporaryDirectory() as d:
        dirs = [pathlib.Path(d) / n for n in ("passing", "failing", "rejected")]
        for p in dirs:
            p.mkdir()
        count, problems = check_passing(tool, directory, dirs[0])
        problems += check_failing(tool, dirs[1])
        problems += check_rejected(tool, dirs[2])
    for p in problems:
        print(p)
    print(f"{count} passing tests, {len(FAILURES)} failing cases, {len(REJECTED)} rejected inputs: {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
