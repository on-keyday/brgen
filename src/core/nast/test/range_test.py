#!/usr/bin/env python3
"""範囲と複数の値の意味を、1 byte の全部の値で確かめる。

    python range_test.py go <nast2go> <ranges.bgn>
    python range_test.py ts <nast2ts> <ranges.bgn>

どの format も 1 byte を読み、FORMATS の条件が真の値だけを受け入れる。
読む側、書く側、数える側の 3 つで同じ値を受け入れ、断ること。
"""
import pathlib
import sys

import bit_values_test


def signed(v):
    return v - 256 if v >= 128 else v


FORMATS = {
    "ArgHalfOpen": lambda v: 10 <= v < 20,
    "ArgClosed": lambda v: 10 <= v <= 20,
    "ArgFrom": lambda v: v >= 250,
    "ArgBelow": lambda v: v < 5,
    "ArgUpTo": lambda v: v <= 5,
    "ArgList": lambda v: v in (7, 9),
    "ArgValueAndRange": lambda v: v == 7 or 128 <= v <= 255,
    "ArgRanges": lambda v: 1 <= v < 3 or 5 <= v <= 7 or v == 200,
    "ArgSigned": lambda v: -5 <= signed(v) <= 3 or signed(v) == -100,
    "ArgEnum": lambda v: 10 <= v <= 19,
    "ArgEnumHalfOpen": lambda v: 10 <= v < 19,
    "ArgEnumList": lambda v: v in (0, 20),
    "ArgBits": lambda v: 1 <= v >> 2 < 3 or 60 <= v >> 2 <= 62,
    "ArgArray": lambda v: v == 1 or 3 <= v < 5,
    "CompareEqual": lambda v: 10 <= v < 20,
    "CompareNotEqual": lambda v: not 10 <= v < 20,
    "CompareNotEqualClosed": lambda v: not 10 <= v <= 20,
    "CompareRangeFirst": lambda v: v < 5,
    "CompareAnd": lambda v: not 10 <= v < 20 and v != 0,
    "CompareEnum": lambda v: 10 <= v < 19,
    "MatchArms": lambda v: v == 1 or v in (2, 4) or v in (5, 8) or (v >= 100),
    "MatchEnum": lambda v: v in (19, 20),
    "MatchConditions": lambda v: v in (1, 7) or (v < 10 and v not in (3, 8)),
}


def value_of(name, v):
    if name == "ArgBits":
        return {"v": v >> 2, "rest": v & 3}
    if name == "ArgArray":
        return {"v": [v]}
    return {"v": signed(v) if name == "ArgSigned" else v}


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    cases = [{"format": n, "data": f"{v:02x}", "value": value_of(n, v)} for n in FORMATS for v in range(256)]
    results = bit_values_test.execute(lang, tool, source, cases, FORMATS, ())
    wrong = {}
    for c, r in zip(cases, results, strict=True):
        want = FORMATS[c["format"]](int(c["data"], 16))
        for key in ("DecodeError", "EncodeError", "SizeError"):
            if want != (not r[key]):
                wrong.setdefault((c["format"], key, "refused" if want else "accepted"), []).append(int(c["data"], 16))
    for (name, key, what), values in wrong.items():
        print(f"{name} {key}: wrongly {what} {values[:20]}")
    print(f"{len(cases)} inputs, {len(wrong)} problems")
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
