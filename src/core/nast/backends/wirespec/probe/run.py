#!/usr/bin/env python3
"""What wirespec does with the forms that nast2wirespec would write (rebrgen ADR 0080).

Each case is a small .wspec in cases/. A case is checked (`wirespec check`), or compiled to C and run:
the C code parses the bytes, prints the values, and serializes them again. The expectation is what was
seen with wirespec 0.4.2; a line that differs says that wirespec changed.

Usage: python src/core/nast/backends/wirespec/probe/run.py [-k TEXT] [--wirespec PATH] [--keep]
"""

import argparse
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent

# (case, what is checked, packet, hex, values, expected): `check` cases expect the start of the
# message of `wirespec check` ("ok" or the error); run cases expect the output of the C program
CHECKS = [
    ("bits_odd", "a group of bits that does not end at a byte", "bitgroup sums to 10 bits, must be multiple of 8"),
    ("fill_then_field", "bytes[remaining] with a field after it", "field 'xs' consumes remaining scope but is not the last wire field"),
    ("within", "[T; fill] within n with a field after it", "field 'qs' consumes remaining scope but is not the last wire field"),
    ("match_on_expr", "match on an expression", "parse error at offset 62: expected identifier, found LParen"),
    ("unicode", "a name that is not ASCII", "parse error at offset 40: unexpected character"),
    ("require", "require with and", "ok"),
    ("dupname", "two fields of one name (the C code does not compile)", "ok"),
    ("recursive", "a packet in itself (the C code does not compile)", "ok"),
    ("big_hex", "WRONG: a hexadecimal number over the largest i64", "parse error at offset 61: invalid hex literal: 0xffffffffffffffff"),
    ("magic", "bytes compared with an integer (the C code does not compile)", "ok"),
]

RUNS = [
    ("ints", "integers of every width and endian", "P", "01" "0002" "030000" "00000004" "0500000000000000" "fa" "fff9" "fffffff8" "fffffffffffffff7",
     ["v.a", "v.b", "v.c", "v.d", "v.e", "v.f", "v.g", "v.h", "v.i"],
     "parse 0 used 33|v.a = 1|v.b = 2|v.c = 3|v.d = 4|v.e = 5|v.f = -6|v.g = -7|v.h = -8|v.i = -9|serialize 0: same"),
    ("bits8", "bits of one byte, big endian: from the top bit", "P", "a1ff", ["v.a", "v.b", "v.z"], "parse 0 used 2|v.a = 5|v.b = 1|v.z = 255|serialize 0: same"),
    ("bits16", "bits of two bytes", "P", "1234", ["v.c", "v.d"], "parse 0 used 2|v.c = 1|v.d = 564|serialize 0: same"),
    ("bits64", "bits of eight bytes", "P", "8000000000000001", ["v.a", "v.b"], "parse 0 used 8|v.a = 1|v.b = 1|serialize 0: same"),
    ("bits_le8", "bits of one byte, little endian: from the low bit", "P", "a10102", ["v.a", "v.b", "v.c"], "parse 0 used 3|v.a = 1|v.b = 20|v.c = 258|serialize 0: same"),
    ("bits_be", "WRONG: a group of 24 bits is read as 4 bytes", "P", "a1123456", ["v.a", "v.b"], "parse 0 used 4|v.a = 0|v.b = 18|serialize 0: 00 12 34 56"),
    ("bits40", "WRONG: a group of 40 bits needs 8 bytes", "P", "0102030405", [], "parse 1 used 0"),
    ("opt", "if cond { T }", "P", "010005", ["v.a", "v.has_b", "v.has_c"], "parse 0 used 3|v.a = 1|v.has_b = 1|v.has_c = 0|serialize 0: same"),
    ("opt", "if cond { T }, the other arm", "P", "0200000005", ["v.has_b", "v.has_c", "v.c"], "parse 0 used 5|v.has_b = 0|v.has_c = 1|v.c = 5|serialize 0: same"),
    ("nested_opt_fields", "a condition on a field in a condition", "P", "010203", ["v.c"], "parse 0 used 3|v.c = 3|serialize 0: same"),
    ("nested_opt_fields", "the input ends in it", "P", "0102", [], "parse 1 used 0"),
    ("arms2", "arms as packets in if", "P", "0101000209", ["v.b1.x", "v.b1.y", "v.has_b2"], "parse 0 used 5|v.b1.x = 1|v.b1.y = 2|v.has_b2 = 0|serialize 0: same"),
    ("arms2", "arms as packets in if, the second arm", "P", "0300000001ff", ["v.b2.z", "v.t"], "parse 0 used 6|v.b2.z = 1|v.t = 255|serialize 0: same"),
    ("arms2", "require after the arms", "P", "0907", [], "parse 3 used 0"),
    ("arms", "WRONG: match in a field reads the first arm", "P", "0300000001ff", ["v.a"], "parse 0 used 5|v.a = 3|serialize 0: 03 00 00 00 01"),
    ("match_expr", "WRONG: match of integers in a field reads the first arm (a = 5 is `_ => u8`)", "P", "050001", ["v.b"], "parse 0 used 3|v.b = 1"),
    ("frame1", "frame: match on a tag", "P", "020000000109", [], "parse 0 used 6|serialize 0: same"),
    ("frame1", "frame: the _ arm", "F", "09aabb", [], "parse 0 used 3|serialize 0: same"),
    ("capsule1", "capsule: the payload must fill its length", "P", "0100020102ff", [], "parse 8 used 0"),
    ("capsule1", "capsule: the payload fills its length", "P", "01000101ff", [], "parse 0 used 5|serialize 0: same"),
    ("enum2", "an enum field keeps a value that it does not name", "P", "09", ["v.k"], "parse 0 used 1|v.k = 9|serialize 0: same"),
    ("exprs", "the value of an enum member written as an integer", "P", "0102aabb0005", ["v.k", "v.n", "v.v"], "parse 0 used 6|v.k = 1|v.n = 2|v.v = 5|serialize 0: same"),
    ("fill16", "[u16; fill]", "P", "0200010002", ["v.xs_count"], "parse 0 used 5|v.xs_count = 2|serialize 0: same"),
    ("fill16", "[u16; fill] with an odd byte left", "P", "02000100", [], "parse 1 used 0"),
    ("within_last", "[T; fill] within n at the end", "P", "020102", ["v.qs_count"], "parse 0 used 3|v.qs_count = 2|serialize 0: same"),
    ("lenbytes", "bytes[n], bytes[m - 1]", "P", "026162000178", ["v.n", "v.m"], "parse 0 used 5|v.n = 2|v.m = 1|serialize 0: 02 61 62 00 01"),
    ("lenbytes", "bytes[m - 1] with m = 0", "P", "0261620000", [], "parse 1 used 0"),
    ("array_nomax", "an array has 256 elements at most", "P", "ff" + "00" * 255, ["v.xs_count"], "parse 0 used 256|v.xs_count = 255|serialize 0: same"),
    ("maxlen", "@max_len raises the limit", "P", "00000003" "0001" "0002" "00ff", ["v.xs_count"], "parse 0 used 10|v.xs_count = 3|serialize 0: same"),
    ("neg", "require on a signed value", "P", "fd", [], "parse 3 used 0"),
    ("let_field", "let", "P", "30", ["v.twice"], "parse 0 used 1|v.twice = 96|serialize 0: same"),
    ("serialize_checks", "serialize checks neither require nor the condition of if", "P", "0105", [], "parse 0 used 2|serialize 0: same|serialize(a = 7, has_b = 1, b = 5) 0: 07 05"),
    ("le_items", "WRONG: the endian of the elements of an array is lost", "P", "01000200", ["v.xs[0]", "v.xs[1]"], "parse 0 used 4|v.xs[0] = 256|v.xs[1] = 512|serialize 0: same"),
    ("le_items_packet", "elements as packets keep it", "P", "01000200", ["v.xs[0].value", "v.xs[1].value"], "parse 0 used 4|v.xs[0].value = 1|v.xs[1].value = 2|serialize 0: same"),
    ("shift16", "u16 << 16 is an int in C: undefined from 0x8000 on, and right by chance here", "P", "8000", ["v.b"], "parse 0 used 2|v.b = 2147483648|serialize 0: same"),
    ("if_enum", "WRONG: if with an enum", "P", "0105", [], "wirespec panics"),
    ("if_bytes", "WRONG: if with bytes", "P", "01aabb", [], "wirespec panics"),
    ("if_items", "WRONG: if with an array", "P", "0100010002", [], "wirespec panics"),
    ("bytes_times", "the condition in the length of bytes", "P", "01aabb09", ["v.b.len", "v.c"], "parse 0 used 4|v.b.len = 2|v.c = 9|serialize 0: same"),
    ("bytes_times", "the condition in the length of bytes, false", "P", "0209", ["v.b.len", "v.c"], "parse 0 used 2|v.b.len = 0|v.c = 9|serialize 0: same"),
    ("member", "WRONG: a field of a nested packet in an expression", "P", "01aa", [], "C compile error"),
    ("enum_items", "WRONG: an array of an enum", "P", "0102", [], "C compile error"),
    ("c_word", "WRONG: a field with a name that C keeps", "P", "01", [], "C compile error"),
    ("two_groups", "WRONG: groups of 8 and 16 bits side by side are one of 24", "P", "123456", [], "parse 1 used 0"),
    ("two_groups_sep", "bytes[0] keeps them apart", "P", "123456", ["v.a", "v.b", "v.c", "v.d"], "parse 0 used 3|v.a = 1|v.b = 2|v.c = 3|v.d = 1110|serialize 0: same"),
    ("fill_one", "one value that fills a range", "P", "020102", ["v.v_count", "v.v[0].y"], "parse 0 used 3|v.v_count = 1|v.v[0].y = 2|serialize 0: same"),
    ("fill_one", "a range longer than the value", "P", "03010203", [], "parse 11 used 0"),
    ("items_require", "require in an element", "P", "0708", [], "parse 3 used 0"),
]

C_MAIN = """#include <stdio.h>
#include "{header}"
int main(void) {{
  static const uint8_t in[] = {{{data}}};
  static {prefix}_t v; size_t used = 0;
  wirespec_result_t r = {prefix}_parse(in, {length}, &v, &used);
  printf("parse %d used %zu\\n", (int)r, used);
  if (r) return 0;
  {prints}
  static uint8_t out[1 << 16]; size_t n = 0;
  r = {prefix}_serialize(&v, out, sizeof out, &n);
  printf("serialize %d:", (int)r); for (size_t i = 0; i < n; i++) printf(" %02x", out[i]); printf("\\n");
  {extra}
  return 0;
}}
"""

EXTRA = {
    "serialize_checks": """v.a = 7; v.has_b = true; v.b = 5;
  r = p_serialize_checks_p_serialize(&v, out, sizeof out, &n);
  printf("serialize(a = 7, has_b = 1, b = 5) %d:", (int)r); for (size_t i = 0; i < n; i++) printf(" %02x", out[i]); printf("\\n");""",
}


def run_case(wirespec, work, case, packet, hexs, values):
    d = work / case
    if not d.exists():
        r = sp.run([wirespec, "compile", str(HERE / "cases" / f"{case}.wspec"), "-t", "c", "-o", str(d)], capture_output=True, text=True)
        if r.returncode:
            shutil.rmtree(d, ignore_errors=True)
            first = next((line for line in r.stderr.splitlines() if line.strip()), "")
            return ("wirespec panics" if "panicked" in r.stderr else "wirespec refuses: " + first)
    data = bytes.fromhex(hexs)
    header = next(d.glob("*.h")).name
    prefix = header[:-2] + "_" + re.sub(r"(?<!^)(?=[A-Z])", "_", packet).lower()
    prints = "".join(f'printf("{e} = %lld\\n", (long long)({e}));' for e in values)
    (d / "main.c").write_text(C_MAIN.format(header=header, prefix=prefix, data=", ".join(str(b) for b in data) or "0",
                                            length=len(data), prints=prints, extra=EXTRA.get(case, "")))
    sources = [str(p) for p in d.glob("*.c")]
    runtime = pl.Path(shutil.which(wirespec) or wirespec).resolve().parent
    include = next((p for p in [pl.Path("/opt/wirespec/runtime"), runtime / "runtime", runtime.parent / "runtime"] if (p / "wirespec_runtime.h").exists()), None)
    r = sp.run(["cc", "-w", f"-I{include}", "-o", str(d / "main"), *sources], capture_output=True, text=True)
    if r.returncode:
        return "C compile error: " + r.stderr.strip().splitlines()[0]
    spaced = " ".join(f"{b:02x}" for b in data)
    lines = sp.run([str(d / "main")], capture_output=True, text=True).stdout.strip().splitlines()
    lines = ["serialize 0: same" if line == f"serialize 0: {spaced}" else line for line in lines]
    return "|".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-k", default="", help="only the cases with this text")
    parser.add_argument("--wirespec", default="wirespec")
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    version = sp.run([args.wirespec, "--version"], capture_output=True, text=True).stdout.strip()
    print(version)
    work = pl.Path(tempfile.mkdtemp(prefix="wirespec_probe_"))
    fails = 0
    try:
        for case, what, want in CHECKS:
            if args.k not in case + what:
                continue
            r = sp.run([args.wirespec, "check", str(HERE / "cases" / f"{case}.wspec")], capture_output=True, text=True)
            got = (r.stdout + r.stderr).strip().splitlines()[0]
            got = "ok" if got.startswith("ok") else re.sub(r"^error: pipeline error: [a-z ]+ error: (layout error: )?", "", got)
            ok = got.startswith(want)
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{case}: {what}: {got}" + ("" if ok else f"\n     want: {want}"))
        for case, what, packet, hexs, values, want in RUNS:
            if args.k not in case + what:
                continue
            got = run_case(args.wirespec, work, case, packet, hexs, values)
            ok = got.startswith(want)
            fails += not ok
            print(("PASS " if ok else "FAIL ") + f"{case}: {what}: {got}" + ("" if ok else f"\n     want: {want}"))
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print(f"different from wirespec 0.4.2: {fails}" if fails else "all as with wirespec 0.4.2")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
