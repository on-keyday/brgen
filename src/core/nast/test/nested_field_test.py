#!/usr/bin/env python3
"""入れ子の match / if にある同じ名前の field の値と available() を、nast2go で確かめる。

    python nested_field_test.py <nast2go> <nested_match_field.bgn> <match_range_union.bgn>

入力の format は自分の中で `u16(data) == expected` を比べる。往復だけでは、違う腕の値を
読んでも気づかないので、正しい値と違う値の両方を入れて、受け入れるか断るかを見る。
"""
import pathlib
import sys

import bit_values_test

# (format, byte 列, 受け入れるか)
NESTED = [
    ("NestedOneType", "01" "05" "05", True),
    ("NestedOneType", "02" "06" "06", True),
    ("NestedOneType", "03" "07" "07", True),
    ("NestedOneType", "03" "07" "08", False),
    ("NestedOneType", "00", True),
    ("NestedTwoTypes", "01" "05" "0005", True),
    ("NestedTwoTypes", "02" "06" "0006", True),
    ("NestedTwoTypes", "03" "1234" "1234", True),
    ("NestedTwoTypes", "03" "1234" "0034", False),
    ("NestedTwoTypes", "04", True),  # data が無いので expected も無い
    ("NestedThreeTypes", "01" "01" "11" "0000000000000011", True),
    ("NestedThreeTypes", "01" "02" "1122" "0000000000001122", True),
    ("NestedThreeTypes", "01" "03" "11223344" "0000000011223344", True),
    ("NestedThreeTypes", "01" "03" "11223344" "0000000000003344", False),
    ("NestedThreeTypes", "01" "04" "33" "0033", True),  # other だけ
    ("NestedThreeTypes", "01" "05", True),  # どちらも無い
    ("NestedThreeTypes", "02" "00" "1122334455667788" "1122334455667788", True),
    ("NestedThreeTypes", "05" "00" "1122334455667788" "1122334455667789", False),
    ("NestedThreeTypes", "06" "00" "4455" "4455", True),
    ("NestedThreeTypes", "07" "00" "4455" "0000000000004455", True),
    ("NestedThreeLevels", "01" "00" "11" "00000011", True),
    ("NestedThreeLevels", "02" "00" "1122" "00001122", True),
    ("NestedThreeLevels", "02" "01" "11" "00000011", True),
    ("NestedThreeLevels", "02" "02" "11223344" "11223344", True),
    ("NestedThreeLevels", "02" "03" "1122" "00001122", True),
    ("NestedThreeLevels", "02" "03" "1122" "00001123", False),
    ("NestedThreeLevels", "02" "04", True),
    ("NestedThreeLevels", "03" "00" "11223344" "11223344", True),
]
RANGES = [
    ("MatchRangeUnion", "01" "02" "aabb", True),
    ("MatchRangeUnion", "02" "0002" "aabb", True),
    ("MatchRangeUnion", "04" "0001" "aa", True),
    ("MatchRangeUnion", "05" "00000001" "aa", True),
    ("MatchRangeUnion", "08" "00000001" "aa", True),
    ("MatchRangeUnion", "09" "00000000", True),
    ("MatchRangeUnion", "0a" "02" "aabb", True),  # 8..10 は 10 を含まない
    ("MatchRangeUnion", "00" "01" "aa", True),
    ("MatchRangeUnion", "0a" "02" "aa", False),
    ("MatchEnumRangeUnion", "00", True),
    ("MatchEnumRangeUnion", "01" "77", True),
    ("MatchEnumRangeUnion", "09" "77", True),
    ("MatchEnumRangeUnion", "0a" "0002" "aabb", True),
    ("MatchEnumRangeUnion", "05" "77", True),  # 名前の無い値も Tag.first..=Tag.last に入る
    ("MatchEnumRangeUnion", "0b" "00000001" "aa", True),
    ("MatchEnumRangeUnion", "0b" "01" "aa", False),
]


def check(tool, source, table, may_skip):
    cases = [{"format": f, "data": d, "value": {}} for f, d, _ in table]
    formats = sorted({f for f, _, _ in table})
    problems = []
    for (name, data, ok), r in zip(table, bit_values_test.execute("go", tool, source, cases, formats, may_skip), strict=True):
        n = len(data) // 2
        if ok and (r["DecodeError"] or r["EncodeError"] or r["SizeError"] or (r["Read"], r["Size"], r["Encoded"]) != (n, n, data)):
            problems.append(f"{name} {data}: {r}")
        if not ok and not r["DecodeError"]:
            problems.append(f"{name} {data}: accepted")
    return problems


def main():
    tool, nested, ranges = (pathlib.Path(p).resolve() for p in sys.argv[1:4])
    # NestedStructs は腕ごとに型が format と整数で違い、nast2go はまだ出せない
    problems = check(tool, nested, NESTED, ("NestedStructs", "NestedMatchFields")) + check(tool, ranges, RANGES, ())
    for p in problems:
        print(p)
    print(f"{len(NESTED) + len(RANGES)} inputs, {len(problems)} problems")
    sys.exit(1 if problems else 0)


if __name__ == "__main__":
    main()
