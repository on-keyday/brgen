#!/usr/bin/env python3
"""An enum of ebm2c keeps every value of its base type.

A C enum is an int or an unsigned int when its members fit in them: an enum whose base type is wider
than 32 bits is a typedef of the base type, and its members are macros. probe.bgn has enums of u64
(members above INT64_MAX), i64 (negative members), u48, and of u32 / i32 (still C enums, with a
_Static_assert of their size). Each value is decoded, checked, encoded again and compared with the
input, under ASan and UBSan, with gcc and clang (-Wall -Wextra -Werror), and the members are used in
a switch.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/c_wide_enum/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))

MAIN = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "probe.h"

static int failed;

#define ROUND(T, value_type, expected, ...) do { \
    static const uint8_t buf[] = {__VA_ARGS__}; \
    DecoderInput in; \
    memset(&in, 0, sizeof in); \
    in.data = buf; \
    in.data_end = buf + sizeof buf; \
    T obj; \
    memset(&obj, 0, sizeof obj); \
    if (T##_decode(&obj, &in)) { printf("%s: decode fails\n", #T); failed = 1; break; } \
    if ((value_type)obj.v != (value_type)(expected)) { printf("%s: decoded a wrong value\n", #T); failed = 1; } \
    uint8_t out[sizeof buf]; \
    EncoderInput o; \
    memset(&o, 0, sizeof o); \
    o.data = out; \
    o.data_end = out + sizeof out; \
    if (T##_encode(&obj, &o)) { printf("%s: encode fails\n", #T); failed = 1; break; } \
    if (memcmp(out, buf, sizeof buf)) { printf("%s: encoded other bytes\n", #T); failed = 1; } \
    printf("%s ok\n", #T); \
} while (0)

/* the members are constants of a case */
static const char* u64_name(U64 v) {
    switch (v) {
        case U64_read: return "read";
        case U64_high: return "high";
        case U64_sign: return "sign";
        case U64_top: return "top";
        default: return "other";
    }
}

static const char* i64_name(I64 v) {
    switch (v) {
        case I64_minus: return "minus";
        case I64_low: return "low";
        case I64_one: return "one";
        default: return "other";
    }
}

int main(void) {
    _Static_assert(sizeof(U64) == 8 && (U64)-1 > 0, "U64 is uint64_t");
    _Static_assert(sizeof(I64) == 8 && (I64)-1 < 0, "I64 is int64_t");
    _Static_assert(sizeof(U48) == 8, "U48 is uint64_t");
    _Static_assert(U64_top == UINT64_MAX && U64_sign == (UINT64_C(1) << 63), "members above INT64_MAX");
    _Static_assert(I64_low == -INT64_C(4294967296), "a negative member");
    ROUND(WideU64, uint64_t, UINT64_C(0x001fffffffffffff), 0x00, 0x1f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff); /* no member */
    ROUND(WideU64, uint64_t, U64_top, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff);
    ROUND(WideU64, uint64_t, U64_high, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00);
    ROUND(WideI64, int64_t, -INT64_C(4294967296), 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00);
    ROUND(WideI64, int64_t, INT64_MIN, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00); /* no member */
    ROUND(WideU48, uint64_t, UINT64_C(0xfedcba987654), 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54); /* no member */
    ROUND(NarrowU32, uint32_t, UINT32_C(0xffffffff), 0xff, 0xff, 0xff, 0xff); /* no member */
    ROUND(NarrowI32, int32_t, INT32_MIN, 0x80, 0x00, 0x00, 0x00); /* no member */
    printf("%s %s %s %s\n", u64_name(U64_top), u64_name((U64)UINT64_C(0x001fffffffffffff)), i64_name(I64_low), i64_name((I64)INT64_MIN));
    return failed;
}
"""

EXPECTED = """WideU64 ok
WideU64 ok
WideU64 ok
WideI64 ok
WideI64 ok
WideU48 ok
NarrowU32 ok
NarrowI32 ok
top other low other
"""


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    work = pl.Path(tempfile.mkdtemp(prefix="c_wide_enum_"))
    ok = True
    try:
        sp.run([TOOLS / "ebmgen", "-i", HERE / "probe.bgn", "-o", work / "probe.ebm"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2c", "-i", work / "probe.ebm", "-o", work / "probe.h"], check=True, capture_output=True)
        (work / "main.c").write_text(MAIN)
        for cc in ("clang", "gcc"):
            if not shutil.which(cc):
                print(f"{cc}: not found, skipped")
                continue
            exe = work / f"main_{cc}"
            build = sp.run([cc, "-std=c17", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-Wall", "-Wextra", "-Werror", "-I", work, "-o", exe, work / "main.c"], capture_output=True, text=True)
            if build.returncode != 0:
                print(f"{cc}: build fails\n{build.stderr}")
                ok = False
                continue
            res = sp.run([exe], capture_output=True, text=True)
            if res.returncode != 0 or res.stdout != EXPECTED:
                print(f"{cc}: rc={res.returncode}\n{res.stdout}{res.stderr}")
                ok = False
            else:
                print(f"{cc}: all passed")
    finally:
        if args.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
