#!/usr/bin/env python3
"""Builds and runs the C examples of web/doc/content/docs/rebrgen/c_output.md, so that they stay true.

Each block that follows `<!-- c_example NAME -->` (and the block between `<!-- c_free_example begin -->`
and `<!-- c_free_example end -->`) is taken as it is. `my_config` becomes the config header
(-DEBM_C_CONFIG_HEADER); the others are put one after another into one .c with the header-only output
of ../example/websocket.bgn, and MAIN below calls them: encode, decode, a frame that comes one byte at
a time, taking the payload out, an unmasked payload (a view of the input), and the encode errors of the
table "encode の例". Under ASan, UBSan and LeakSanitizer.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/c_output_doc/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))
DOC = WORK_DIR.parent / "web" / "doc" / "content" / "docs" / "rebrgen" / "c_output.md"
BGN = WORK_DIR.parent / "example" / "websocket.bgn"

# the order in the .c; my_config is the config header
NAMES = ["c_free_example", "decode_once", "on_error", "try_frame", "take_payload", "write_frame"]

MAIN = r"""
static uint8_t payload[300];

static void encode_error(const char* what, Frame* f) {
    uint8_t out[512];
    ConnWriter w;
    memset(&w, 0, sizeof w);
    w.out.data = out;
    w.out.data_end = out + sizeof out;
    int res = Frame_encode(f, &w.out);
    printf("%s: %d [%s]\n", what, res, w.text ? w.text : "");
}

int main(void) {
    for (size_t i = 0; i < sizeof payload; i++) payload[i] = (uint8_t)(i * 7);
    static uint8_t out[512];
    ConnWriter w;
    size_t n = write_frame(&w, payload, sizeof payload, out, sizeof out);
    printf("write_frame: %zu\n", n);
    printf("decode_once: %d\n", decode_once(out, n));

    /* one byte at a time: wait for need */
    ConnReader r;
    Frame f;
    size_t len = 1;
    int tries = 0, res;
    while ((res = try_frame(&r, out, len, &f)) == 0) {
        tries++;
        if (r.need <= len || r.need > n) {
            printf("need %zu after %zu bytes\n", r.need, len);
            return 1;
        }
        len = r.need;
    }
    printf("try_frame: %d after %d waits at %zu bytes\n", res, tries, len);
    size_t size;
    int owned;
    uint8_t* p = take_payload(&f, &r.d.free.base, &size, &owned);
    printf("take_payload: %zu bytes, owned %d, same %d\n", size, owned, size == sizeof payload && memcmp(p, payload, size) == 0);
    if (owned) free(p);

    /* not masked: the payload may be a view of the input */
    static const uint8_t plain[] = {0x82, 3, 'a', 'b', 'c'};
    res = try_frame(&r, plain, sizeof plain, &f);
    p = take_payload(&f, &r.d.free.base, &size, &owned);
    int in_input = (uintptr_t)p >= (uintptr_t)plain && (uintptr_t)p <= (uintptr_t)(plain + sizeof plain);
    printf("plain: %d, %zu bytes, owned %d, %s\n", res, size, owned, owned ? (in_input ? "owned but in the input" : "allocated") : (in_input || size == 0 ? "a view" : "not owned and not in the input"));
    if (owned) free(p);

    /* broken */
    static const uint8_t bad[] = {0x83, 0x80, 1, 2, 3, 4};
    res = try_frame(&r, bad, sizeof bad, &f);
    printf("bad opcode: %d [%s]\n", res, r.text ? r.text : "");

    /* the table of "encode の例" */
    ARRAY_OF(uint8_t, 4) key = {1, 2, 3, 4};
    memset(&f, 0, sizeof f);
    Frame_set_FIN(&f, 1);
    Frame_set_Opcode(&f, OpCode_BinaryFrame);
    int ok = Frame_set_ExtendedPayloadLength(&f, 300);
    f.PayloadLength = 126;
    f.Payload.data = payload;
    f.Payload.size = 300;
    printf("set ExtendedPayloadLength first: %d\n", ok);
    encode_error("ExtendedPayloadLength first", &f);
    memset(&f, 0, sizeof f);
    Frame_set_FIN(&f, 1);
    Frame_set_Opcode(&f, OpCode_BinaryFrame);
    f.PayloadLength = 3;
    ok = Frame_set_MaskingKey(&f, key);
    f.Mask = 1;
    f.Payload.data = payload;
    f.Payload.size = 3;
    printf("set MaskingKey first: %d\n", ok);
    encode_error("MaskingKey first", &f);
    memset(&f, 0, sizeof f);
    Frame_set_FIN(&f, 1);
    Frame_set_Opcode(&f, OpCode_BinaryFrame);
    f.PayloadLength = 5;
    f.Payload.data = payload;
    f.Payload.size = 10;
    encode_error("size differs", &f);
    memset(&f, 0, sizeof f);
    Frame_set_FIN(&f, 1);
    Frame_set_Opcode(&f, OpCode_BinaryFrame);
    f.PayloadLength = 126; /* 16 bits: 70000 does not fit */
    ok = Frame_set_ExtendedPayloadLength(&f, 70000);
    f.Payload.data = payload;
    f.Payload.size = 300;
    printf("set 70000 with 126: %d\n", ok);
    encode_error("70000 with 126", &f);
    return 0;
}
"""

EXPECTED = [
    "write_frame: 308",
    "decode_once: 0",
    "try_frame: 1 after 4 waits at 308 bytes",
    "take_payload: 300 bytes, owned 1, same 1",
    "plain: 1, 3 bytes, owned 1, allocated",
    "bad opcode: -1 [Frame.Opcode: check failed: Opcode.is_defined == true]",
    "set ExtendedPayloadLength first: 0",
    "ExtendedPayloadLength first: -1 [Frame.ExtendedPayloadLength: the condition chooses the case Frame_CASE_ExtendedPayloadLength_1, but case_of_ExtendedPayloadLength names another case]",
    "set MaskingKey first: 0",
    "MaskingKey first: -1 [Frame.MaskingKey: the condition chooses the case Frame_CASE_MaskingKey, but case_of_MaskingKey names another case]",
    "size differs: -1 [Frame.Payload: the number of elements does not match its length]",
    "set 70000 with 126: 0",
    "70000 with 126: -1 [Frame.ExtendedPayloadLength: the condition chooses the case Frame_CASE_ExtendedPayloadLength_1, but case_of_ExtendedPayloadLength names another case]",
]


def blocks(doc: str) -> dict:
    found = {name: code for name, code in re.findall(r"<!-- c_example (\w+) -->\s*```c\n(.*?)```", doc, re.S)}
    m = re.search(r"<!-- c_free_example begin -->\s*```c\n(.*?)```\s*<!-- c_free_example end -->", doc, re.S)
    if m:
        found["c_free_example"] = m.group(1)
    return found


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    found = blocks(DOC.read_text(encoding="utf-8"))
    missing = [n for n in NAMES + ["my_config"] if n not in found]
    if missing:
        print(f"not in {DOC}: {missing}")
        return 1
    unused = sorted(set(found) - set(NAMES) - {"my_config"})
    if unused:
        print(f"blocks that no test runs (add them to NAMES and MAIN): {unused}")
        return 1
    work = pl.Path(tempfile.mkdtemp(prefix="c_output_doc_"))
    try:
        (work / "my_config.h").write_text(found["my_config"])
        parts = ["#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include \"ws.h\"\n"]
        parts += [f"/* ---- {n} ---- */\n{found[n]}" for n in NAMES]
        parts.append(MAIN)
        (work / "main.c").write_text("\n".join(parts))
        sp.run([TOOLS / "ebmgen", "-i", BGN, "-o", work / "ws.ebm"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2c", "-i", work / "ws.ebm", "-o", work / "ws.h"], check=True, capture_output=True)
        cc = shutil.which("clang") or "clang"
        r = sp.run([cc, "-g", "-std=c11", "-fsanitize=address,undefined", "-Wall", "-Wextra", "-Wno-unused-variable", "-Wno-unused-function",
                    '-DEBM_C_CONFIG_HEADER="my_config.h"', "main.c", "-o", "main"], cwd=work, capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            return 1
        r = sp.run([work / "main"], cwd=work, capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=1"))
        print(r.stdout, end="")
        got = r.stdout.splitlines()
        ok = r.returncode == 0 and got == EXPECTED and "Sanitizer" not in r.stderr and "runtime error" not in r.stderr
        if not ok:
            print(r.stderr[-4000:])
            for g, e in zip(got + [""] * len(EXPECTED), EXPECTED):
                if g != e:
                    print(f"! got  {g}\n  want {e}")
        print("all passed" if ok else "failed")
        return 0 if ok else 1
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)


if __name__ == "__main__":
    sys.exit(main())
