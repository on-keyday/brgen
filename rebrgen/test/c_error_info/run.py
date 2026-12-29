#!/usr/bin/env python3
"""What the C code of ebm2c reports when a decode or an encode fails (ADR 0074).

probe.bgn is built 3 times, each under ASan and UBSan:
- with EBM_EMIT_ERROR_INFO: each failure gives a struct EbmError (kind, text, offset, value, and the input of
  the call with is_encode: checked against the one that was passed);
- with EBM_EMIT_ERROR_INFO and EBM_NO_ERROR_TEXT: the same, with the text "";
- with neither: set_last_error gets the text, as before;
- with EBM_EMIT_ERROR_INFO in a config header (-DEBM_C_CONFIG_HEADER): with two header-only files in
  one .c, and with the header and the source (--output-mode=header / source) in two .c files.
The results are compared with EXPECTED.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/c_error_info/run.py [--keep]
"""

import argparse
import itertools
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

#if defined(WITH_INFO) && !defined(EBM_C_CONFIG_HEADER)
struct EbmError;
void got_error(const struct EbmError* e);
#define EBM_EMIT_ERROR_INFO(info) got_error(info)
#endif
#ifdef SPLIT
#include "probe_split.h" /* --output-mode=header; the functions are in probe_split.c */
#else
#include "probe.h"
#endif
#ifdef SECOND
#include "second.h" /* a second header-only file in the same .c */
#endif

static const char* kinds[] = {"unspecified", "short-input", "invalid", "value", "short-output", "unsupported"};
static char last[256];
static const void* current_input; /* the DecoderInput or EncoderInput of the call */
static int current_is_encode;

#ifdef WITH_INFO
void got_error(const struct EbmError* e) {
    char offset[32] = "-";
    if (e->offset != (size_t)-1) snprintf(offset, sizeof offset, "%zu", e->offset);
    snprintf(last, sizeof last, "%s offset=%s value=%llu [%s]%s", kinds[e->kind], offset, (unsigned long long)e->value, e->text,
             e->input == current_input && e->is_encode == current_is_encode ? "" : " (another input)");
}
#else
static void set_last_error(const char* msg) {
    snprintf(last, sizeof last, "[%s]", msg);
}
#endif

static int append(DecoderInput* self, VECTOR_OF(void)* v, const void* e, size_t n, const char* t) {
    (void)self, (void)v, (void)e, (void)n, (void)t;
    return -1; /* an allocation that fails */
}

static int reserve(DecoderInput* self, VECTOR_OF(void)* v, size_t size, size_t elem_size) {
    (void)self, (void)v, (void)size, (void)elem_size;
    return -1; /* an allocation that fails */
}

#define DECODE(T, ...) DECODE_WITH(T, NULL, __VA_ARGS__)
#define DECODE_WITH(T, reserve_, ...) do { \
    static const uint8_t buf[] = {__VA_ARGS__}; \
    DecoderInput in; \
    memset(&in, 0, sizeof in); \
    in.data = buf; \
    in.data_end = buf + sizeof buf; \
    in.append = append; \
    in.reserve = reserve_; \
    current_input = &in; \
    current_is_encode = 0; \
    in.set_last_error = set_error_handler; \
    T obj; \
    last[0] = 0; \
    int res = T##_decode(&obj, &in); \
    printf("decode %s: %s %s\n", #T, res ? "fails" : "ok", last); \
} while (0)

#define ENCODE(T, obj, size) do { \
    uint8_t out[16]; \
    EncoderInput o; \
    memset(&o, 0, sizeof o); \
    o.data = out; \
    o.data_end = out + (size); \
    o.set_last_error = set_error_handler; \
    current_input = &o; \
    current_is_encode = 1; \
    last[0] = 0; \
    int res = T##_encode(&(obj), &o); \
    printf("encode %s: %s %s\n", #T, res ? "fails" : "ok", last); \
} while (0)

#ifdef WITH_INFO
#define set_error_handler NULL
#else
#define set_error_handler set_last_error
#endif

int main(void) {
    DECODE(Item, 0x00);                /* length is not there */
    DECODE(Item, 0x00, 70);            /* length > 63 */
    DECODE(Item, 0x00, 2, 'a');        /* data is short */
    DECODE(Msg, 1, 0x00);              /* in an element: the inner error is kept */
    DECODE(Label, 0x40);               /* error() */
    Item item;
    memset(&item, 0, sizeof item);
    item.length = 70;
    ENCODE(Item, item, 16);            /* a check on the value */
    uint8_t three[3] = {1, 2, 3};
    item.length = 2;
    item.data.data = three;
    item.data.size = 3;
    ENCODE(Item, item, 16);            /* the vector and its length */
    item.data.size = 2;
    ENCODE(Item, item, 0);             /* no room */
    ENCODE(Item, item, 3);             /* no room for data */
    DECODE_WITH(Masked, reserve, 7, 2, 1, 2); /* input.map: reserve fails (after d is read: offset 4) */
    DECODE(Masked, 7, 2, 1, 2);        /* input.map: append fails */
    DECODE(Tail, 0, 9);                /* the 3 bytes after b: 1 is left, 2 are missing: 3 needed at offset 1 */
    DECODE(TailCount, 3, 1, 2, 3);     /* 3 u16 and 1 byte after b, 3 bytes left: 2 elements missing, 5 at least */
#ifdef SECOND
    DECODE(Second, 1);
#endif
    return 0;
}
"""

EXPECTED_INFO = [
    "decode Item: fails short-input offset=1 value=1 [Item.length: input ends]",
    "decode Item: fails invalid offset=- value=0 [Item.length: check failed: length <= 63]",
    "decode Item: fails short-input offset=2 value=2 [Item.data: input ends]",
    "decode Msg: fails short-input offset=2 value=1 [Item.length: input ends]",
    "decode Label: fails invalid offset=- value=0 [Label.decode: unexpected label]",
    "encode Item: fails value offset=- value=0 [Item.length: check failed: length <= 63]",
    "encode Item: fails value offset=- value=3 [Item.data: the number of elements does not match its length]",
    "encode Item: fails short-output offset=0 value=1 [Item.flags..kind: output full]",
    "encode Item: fails short-output offset=2 value=2 [Item.data: output full]",
    "decode Masked: fails unspecified offset=4 value=0 [allocation failed]",
    "decode Masked: fails unspecified offset=4 value=0 [allocation failed]",
    "decode Tail: fails short-input offset=1 value=3 [Tail.b: Input is too short for the fields after the array]",
    "decode TailCount: fails short-input offset=1 value=5 [TailCount.b: Input is too short for the fields after the array]",
]


CONFIG = r"""
/* the macros of the user, for every generated file (-DEBM_C_CONFIG_HEADER) */
struct EbmError;
void got_error(const struct EbmError* e);
#define EBM_EMIT_ERROR_INFO(info) got_error(info)
"""

SECOND = "format Second:\n    x :u16\n"


def run(work: pl.Path, name: str, defines: list[str], sources: list[str] = []) -> list[str] | None:
    cc = shutil.which("clang") or "clang"
    exe = work / name
    r = sp.run([cc, "-g", "-std=c11", "-fsanitize=address,undefined", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-parameter",
                *defines, "main.c", *sources, "-o", exe], cwd=work, capture_output=True, text=True)
    if r.returncode != 0:
        print(f"{name}: compile error\n{r.stdout}{r.stderr}")
        return None
    r = sp.run([exe], cwd=work, capture_output=True, text=True)
    if r.returncode != 0 or "Sanitizer" in r.stderr or "runtime error" in r.stderr:
        print(f"{name}: exit {r.returncode}\n{r.stderr}")
        return None
    return r.stdout.splitlines()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="c_error_info_"))
    ok = True
    try:
        (work / "main.c").write_text(MAIN)
        sp.run([TOOLS / "ebmgen", "-i", HERE / "probe.bgn", "-o", work / "probe.ebm"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2c", "-i", work / "probe.ebm", "-o", work / "probe.h"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2c", "-i", work / "probe.ebm", "--output-mode=header", "-o", work / "probe_split.h"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2c", "-i", work / "probe.ebm", "--output-mode=source", "--include-header=probe_split.h", "-o", work / "probe_split.c"], check=True, capture_output=True)
        (work / "second.bgn").write_text(SECOND)
        sp.run([TOOLS / "ebmgen", "-i", work / "second.bgn", "-o", work / "second.ebm"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2c", "-i", work / "second.ebm", "-o", work / "second.h"], check=True, capture_output=True)
        (work / "config.h").write_text(CONFIG)
        config = ["-DWITH_INFO", '-DEBM_C_CONFIG_HEADER="config.h"']
        no_text = [line.split(" [")[0] + " []" for line in EXPECTED_INFO]
        # the text alone: what set_last_error gets
        text_only = [line.split(": fails ")[0] + ": fails [" + line.split(" [", 1)[1] for line in EXPECTED_INFO]
        for name, defines, sources, expected in [
            ("info", ["-DWITH_INFO"], [], EXPECTED_INFO),
            ("no_text", ["-DWITH_INFO", "-DEBM_NO_ERROR_TEXT"], [], no_text),
            ("set_last_error", [], [], text_only),
            ("config_two_files", config + ["-DSECOND"], [], EXPECTED_INFO + ["decode Second: fails short-input offset=0 value=2 [Second.x: input ends]"]),
            ("config_split", config + ["-DSPLIT"], ["probe_split.c"], EXPECTED_INFO),
        ]:
            got = run(work, name, defines, sources)
            if got is None:
                ok = False
                continue
            if got != expected:
                ok = False
                print(f"{name}: not as expected")
                for g, e in itertools.zip_longest(got, expected, fillvalue=""):
                    print(f"  {g}" if g == e else f"! {g}\n    expected: {e}")
            else:
                print(f"{name}: {len(got)} as expected")
    finally:
        if args.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    print("all passed" if ok else "failed")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
