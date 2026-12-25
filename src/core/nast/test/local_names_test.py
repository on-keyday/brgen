#!/usr/bin/env python3
"""生成する関数の局所変数の名前 (backend/names.hpp) を確かめる。

    python local_names_test.py go <nast2go> <local_names.bgn>
    python local_names_test.py ts <nast2ts> <local_names.bgn>

確かめること:
  衝突    重なる名前をわざと使った入力 (local_names.bgn) の生成物が動き、読んだ値と
          書いた byte 列が CASES と一致する
  安定    関係の無い format や comment を前に足しても、元からある宣言の code が 1 字も変わらない
"""
import pathlib
import re
import subprocess
import sys
import tempfile

import bit_values_test

# (format, 入力の byte 列, 読んだ値)
CASES = [
    ("Fields", "07" "28" "02" "0102" "0304" "0506" "0708" "000100020003000400050006",
     {"a": 7, "f": 1, "g": 8, "h": 2, "x": 0x102, "x2": 0x304, "in_x": 0x506, "xs": [{"n": 7}, {"n": 8}],
      "ys": [[1, 2, 3], [4, 5, 6]]}),
    ("Unnamed", "03" "fffe" "04" "09", {"a": 9}),
    ("SameName", "01" "1234", {"k": 1, "v": 0x1234}),
    ("SameName", "02" "12345678", {"k": 2, "v": 0x12345678}),
    ("UserLocals", "010002000300", {"a": 1, "b": 2, "c": 3}),
    ("Underscores", "0a27", {"x": 10, "y": 39}),  # 10 + (11 + 3 * 2 + 4 * 3)
    ("MethodNames", "01010203040506", {"decode": 1, "read": 1, "encode": 2, "write": 3, "append": 4,
                                       "encoded_size": 5, "decode_slice": 6}),
]

ADDED = """# an unrelated comment
format Added0:
    x :u16
    y :[x]u8

format Added1:
    p :u3
    q :u5

"""


def plain(v):
    if isinstance(v, dict):
        return {k.lower().replace("_", ""): plain(x) for k, x in v.items()}
    if isinstance(v, list):
        return [plain(x) for x in v]
    return v


def drop_kind(value):
    """値の field を 1 段にし、どの腕かを表す `$kind` を除く。"""
    return {k: v for k, v in bit_values_test.fields_of(value).items() if not k.startswith("$")}


def check_values(lang, tool, source):
    cases = [{"format": f, "data": d, "value": v} for f, d, v in CASES]
    results = bit_values_test.execute(lang, tool, source, cases, sorted({c["format"] for c in cases}), ())
    problems = []
    for c, r in zip(cases, results, strict=True):
        errors = [r[k] for k in ("DecodeError", "EncodeError", "SizeError") if r[k]]
        n = len(c["data"]) // 2
        if errors or plain(drop_kind(r["Value"])) != plain(c["value"]) or (r["Read"], r["Size"], r["Encoded"]) != (n, n, c["data"]):
            problems.append(f"{c['format']} {c['data']}: got {r}, want {c['value']}")
    return problems


def generate(tool, source):
    r = subprocess.run([str(tool), "-i", str(source)], capture_output=True, text=True, encoding="utf-8")
    if r.returncode != 0:
        sys.exit(f"{tool} exited with {r.returncode}:\n{r.stderr}")
    return r.stdout


def declarations(text):
    # 飛ばした理由の comment は .bgn の行番号を含むので比べない
    text = re.sub(r"(?m)^// nast2\w+: skipped .*$", "", text)
    return [d.strip() for d in re.split(r"(?m)^(?=func |type |const |function |export )", text)]


def check_stable(tool, source):
    text = source.read_text(encoding="utf-8")
    before = declarations(generate(tool, source))
    with tempfile.TemporaryDirectory() as tmp:
        changed = pathlib.Path(tmp) / "changed.bgn"
        changed.write_text(ADDED + text, encoding="utf-8")
        after = set(declarations(generate(tool, changed)))
    # 先頭 (package と import) は、足した format が使う物で変わってよい
    return [f"changed by an unrelated format: {d[:200]}" for d in before[1:] if d not in after]


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    if lang not in ("go", "ts"):
        sys.exit(f"unknown language {lang}")
    problems = check_values(lang, tool, source) + check_stable(tool, source)
    for p in problems:
        print(p)
    print(f"{len(problems)} problems")
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
