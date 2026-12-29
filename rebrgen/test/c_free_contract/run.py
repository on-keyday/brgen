#!/usr/bin/env python3
"""Builds and runs the example of the free contract of the C output (web/doc/content/docs/rebrgen/c_output.md).

The C code between `<!-- c_free_example begin -->` and `<!-- c_free_example end -->` is taken as it is,
and used to decode the formats of probe.bgn (bytes read without a copy, input.map, a vector of
formats, a format that holds itself): a decode that succeeds, one cut at every length, and one
whose n-th allocation fails, each followed by <format>_free. Under ASan and LeakSanitizer. The free
handler of the example skips only the vectors of capacity 0, so a view of the input with a capacity
is a bad free here, and an append or reserve that gets a view (capacity 0, data) stops the test.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/c_free_contract/run.py [--keep]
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

MAIN = r"""
#include <stdio.h>
#include "probe.h"
#include "example.inc"

static long fail_at, calls;
/* capacity 0 with data is a view (c_output.md): the generated code must not grow it */
static void not_a_view(const VECTOR_OF(void)* v, const char* what) {
    if (v->capacity == 0 && v->data) {
        printf("FAIL %s got a view\n", what);
        abort();
    }
}
static int failing_append(DecoderInput* self, VECTOR_OF(void)* v, const void* e, size_t n, const char* t) {
    not_a_view(v, "append");
    if (++calls == fail_at) return -1;
    return my_append(self, v, e, n, t);
}
/* a reserve that fails may have grown the vector part of the way first */
static int failing_reserve(DecoderInput* self, VECTOR_OF(void)* v, size_t size, size_t n) {
    not_a_view(v, "reserve");
    if (++calls == fail_at) {
        if (size > v->capacity + 1) (void)my_reserve(self, v, v->capacity + (size - v->capacity) / 2, n);
        return -1;
    }
    return my_reserve(self, v, size, n);
}
static void* failing_allocate(DecoderInput* self, size_t size) {
    if (++calls == fail_at) return NULL;
    return my_allocate(self, size);
}

/* decodes buf[0..len) (a copy of it, so that ASan sees a read out of it), then frees */
#define CHECK(T, show, ...) do { \
    static const uint8_t src[] = {__VA_ARGS__}; \
    size_t full = sizeof src; \
    for (size_t len = 0; len <= full; len++) { /* every cut, and the whole */ \
        for (long n = 0;; n++) { /* n = 0: nothing fails; then the n-th allocation fails */ \
            uint8_t* buf = malloc(len ? len : 1); \
            memcpy(buf, src, len); \
            MyDecoder d; \
            my_decoder(&d, buf, len); \
            d.base.append = failing_append; \
            d.base.reserve = failing_reserve; \
            d.base.allocate = failing_allocate; \
            fail_at = n, calls = 0; \
            T obj; \
            int res = T##_decode(&obj, &d.base); \
            if (n == 0 && len == full) { \
                if (res != 0) { printf("FAIL %s: the whole input does not decode\n", #T); failed = 1; } \
                else { show; } \
            } \
            T##_free(&obj, &d.free.base); \
            free(buf); \
            if (n > 0 && calls < n) break; /* every allocation was tried */ \
            if (n == 0 && calls == 0) break; \
            if (n > 1000) break; \
        } \
    } \
    printf("checked %s\n", #T); \
} while (0)

int main(void) {
    int failed = 0;
    /* the capacity: 0 for a view of the input, more for what reserve or append made */
    CHECK(Label, printf("Label %.*s capacity %zu\n", (int)obj.data.size, (char*)obj.data.data, obj.data.capacity), 3, 'a', 'b', 'c');
    CHECK(Name,
          printf("Name %zu %.*s %.*s\n", obj.labels.size, (int)obj.labels.data[0].data.size, (char*)obj.labels.data[0].data.data,
                 (int)obj.labels.data[1].data.size, (char*)obj.labels.data[1].data.data),
          2, 2, 'h', 'i', 3, 'c', 'o', 'm');
    CHECK(Masked, printf("Masked %.*s %.*s capacity %d %zu\n", (int)obj.d.size, (char*)obj.d.data, (int)obj.tail.size, (char*)obj.tail.data, obj.d.capacity != 0, obj.tail.capacity),
          0x20, 3, 'A', 'B', 'C', '!', '?');
    CHECK(Tree,
          printf("Tree %zu %c %c %c\n", obj.children.size, obj.children.data[0]->name.data.data[0], obj.children.data[1]->children.data[0]->name.data.data[0], obj.name.data.data[0]),
          2, 0, 1, 'x', 1, 0, 1, 'y', 1, 'z', 1, 'r');
    CHECK(Empties, printf("Empties %zu %zu\n", obj.a.size, obj.b.size), 5);
    return failed;
}
"""

EXPECTED = ["Label abc capacity 0", "Name 2 hi com", "Masked abc !? capacity 1 0", "Tree 2 x y r", "Empties 5 5"]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    m = re.search(r"<!-- c_free_example begin -->\s*```c\n(.*?)```\s*<!-- c_free_example end -->", DOC.read_text(encoding="utf-8"), re.S)
    if not m:
        print(f"no example in {DOC}")
        return 1
    work = pl.Path(tempfile.mkdtemp(prefix="c_free_contract_"))
    try:
        (work / "example.inc").write_text(m.group(1))
        (work / "main.c").write_text(MAIN)
        sp.run([TOOLS / "ebmgen", "-i", HERE / "probe.bgn", "-o", work / "probe.ebm"], check=True, capture_output=True)
        sp.run([TOOLS / "ebm2c", "-i", work / "probe.ebm", "-o", work / "probe.h"], check=True, capture_output=True)
        cc = shutil.which("clang") or "clang"
        r = sp.run([cc, "-g", "-std=c11", "-fsanitize=address,undefined", "-Wall", "-Wextra", "-Wno-unused-variable", "-Wno-unused-function",
                    "main.c", "-o", "main"], cwd=work, capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            return 1
        r = sp.run([work / "main"], cwd=work, capture_output=True, text=True, env=dict(os.environ, ASAN_OPTIONS="detect_leaks=1"))
        print(r.stdout, end="")
        got = [line for line in r.stdout.splitlines() if not line.startswith("checked")]
        ok = r.returncode == 0 and got == EXPECTED and "Sanitizer" not in r.stderr
        if not ok:
            print(r.stderr[-4000:])
            print(f"want: {EXPECTED}")
        print("all passed" if ok else "failed")
        return 0 if ok else 1
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)


if __name__ == "__main__":
    sys.exit(main())
