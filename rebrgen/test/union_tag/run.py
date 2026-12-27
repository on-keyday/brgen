#!/usr/bin/env python3
"""The tag of a union in ebm2c (README.md).

For each case: decode an input that holds one case of a union, change a field of the condition so
that it chooses another case, then call the getter, encode and free. With the tag (the default) the
getter gives NULL, encode fails (or writes no case when the condition chooses none) and free
releases what decode allocated, which AddressSanitizer checks. With --omit-union-tag the structs
have the size they had without a tag, and two headers of the two settings build in one program.
"""

import argparse
import os
import pathlib as pl
import re
import subprocess
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
TOOLS = ROOT / "tool"
EXE = ".exe" if os.name == "nt" else ""

# format, input, the change of the condition, the getter of the case the condition then chooses
# (None: not called), what encode returns after the change
CASES = [
    ("TwoCases", "0203616263", "v.kind = 1;", "TwoCases_get_a", -1),
    ("ElseCase", "05026162", "v.kind = 1;", "ElseCase_get_a", -1),
    ("Nested", "02026162", "v.kind = 3;", "Nested_get_c", -1),
    ("Nested", "010100010002", "v.kind = 2;", "Nested_get_b", -1),
    ("NestedLayout", "03010000000000000008abcd", "", None, 0),
    ("NestedLayout", "03010000000000000008abcd", "v.kind = 2;", "NestedLayout_get_b", -1),
    ("SameType", "010100010002", "v.kind = 2;", None, -1),
    ("Bits", "010012", "v.kind = 2;", "Bits_get_c", -1),
    # the condition chooses no case: encode writes none, as without the tag
    ("OneCase", "010200010002", "v.flag = 0;", "OneCase_get_v", 0),
    ("Chain", "01000505", "v.kind = 2;", "Chain_get_pair", -1),
]

CALLBACKS = r"""
typedef struct { void* data; size_t size; size_t capacity; } GenericVector;
static const uint8_t *input_begin, *input_end;
static int append(struct DecoderInput* self, VECTOR_OF(void)* v_, const void* e, size_t n, const char* t) {
    (void)self; (void)t;
    GenericVector* v = (GenericVector*)v_;
    if (v->size >= v->capacity) {
        size_t c = v->capacity ? v->capacity * 2 : 4;
        void* d = realloc(v->data, c * n);
        if (!d) return -1;
        v->data = d;
        v->capacity = c;
    }
    memcpy((char*)v->data + v->size * n, e, n);
    v->size++;
    return 0;
}
/* bytes of a known length point into the input (as in the unictest harness) */
static void free_vector(FreeFunctionInput* self, VECTOR_OF(void)* v_, size_t n) {
    (void)self;
    GenericVector* v = (GenericVector*)v_;
    if (n == 1 && v->data && (const uint8_t*)v->data >= input_begin && (const uint8_t*)v->data <= input_end) return;
    free(v->data);
}
#ifdef EBM_ALLOCATE
static void* allocate(struct DecoderInput* self, size_t size) { (void)self; return malloc(size); }
static void deallocate(struct FreeFunctionInput* self, void* p) { (void)self; free(p); }
#endif
static uint8_t* from_hex(const char* hex, size_t* len) {
    *len = strlen(hex) / 2;
    uint8_t* b = malloc(*len ? *len : 1);
    for (size_t i = 0; i < *len; i++) sscanf(hex + i * 2, "%2hhx", &b[i]);
    return b;
}
static void inputs(const uint8_t* b, size_t len, DecoderInput* in, FreeFunctionInput* fi) {
    input_begin = b;
    input_end = b + len;
    memset(in, 0, sizeof(*in));
    in->data = b;
    in->data_end = b + len;
    in->append = append;
    memset(fi, 0, sizeof(*fi));
    fi->free = free_vector;
#ifdef EBM_ALLOCATE
    in->allocate = allocate;
    fi->deallocate = deallocate;
#endif
#ifdef EBM_DECODER_FREE_INPUT
    in->free_input = fi;
#endif
}
"""


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, **kw)


def generate(work, name, bgn, flags):
    ebm = work / f"{name}.ebm"
    r = run([TOOLS / f"ebmgen{EXE}", "-i", bgn, "-o", ebm])
    if r.returncode != 0:
        sys.exit(f"ebmgen {bgn}: {r.stderr}")
    r = run([TOOLS / f"ebm2c{EXE}", "-i", ebm, *flags])
    if r.returncode != 0:
        sys.exit(f"ebm2c {bgn} {flags}: {r.stderr}")
    (work / f"{name}.h").write_text(r.stdout)
    return r.stdout


def program(header, body):
    return ("#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <stdint.h>\n#include <stdbool.h>\n"
            f'#include "{header}"\n{CALLBACKS}\nint main(int argc, char** argv) {{\n{body}\n}}\n')


def case_body(fmt, hex_, change, getter):
    get = ""
    if getter:
        get = f'    printf("get=%s ", {getter}(&v) ? "value" : "null");\n'
    return f"""    size_t len; uint8_t* b = from_hex("{hex_}", &len);
    DecoderInput in; FreeFunctionInput fi; inputs(b, len, &in, &fi);
    {fmt} v; memset(&v, 0, sizeof(v));
    if ({fmt}_decode(&v, &in) != 0) {{ printf("decode failed\\n"); return 1; }}
    if (argc > 1) {{
    {change}
{get}    }}
    uint8_t out[256]; EncoderInput o; memset(&o, 0, sizeof(o)); o.data = out; o.data_end = out + sizeof(out);
    printf("encode=%d\\n", {fmt}_encode(&v, &o));
    {fmt}_free(&v, &fi);
    free(b);
    return 0;"""


def compile_run(work, name, source, args=()):
    c = work / f"{name}.c"
    exe = work / f"{name}{EXE}"
    c.write_text(source)
    r = run(["clang", "-std=gnu17", "-g", "-w", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-I", work, "-o", exe, c])
    if r.returncode != 0:
        return None, r.stderr
    r = run([exe, *args], env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1"})
    return r.returncode, r.stdout + r.stderr


def sizes(work, name, header_text, structs):
    body = "".join(f'    printf("{s} %zu\\n", sizeof(struct {s}));\n' for s in structs)
    code, out = compile_run(work, name, program(f"{name}.h", body))
    if code != 0:
        sys.exit(f"sizeof of {name}: {out}")
    return dict(line.split() for line in out.splitlines() if line)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    work = pl.Path(tempfile.mkdtemp(prefix="union_tag_"))
    failures = []
    tagged = generate(work, "tagged", HERE / "union_tag.bgn", [])
    omitted = generate(work, "omitted", HERE / "union_tag.bgn", ["--omit-union-tag"])

    for i, (fmt, hex_, change, getter, encoded) in enumerate(CASES):
        for mode, header in (("tagged", "tagged.h"), ("omitted", "omitted.h")):
            source = program(header, case_body(fmt, hex_, change, getter))
            # unchanged: decode, encode and free of the case decode wrote
            code, out = compile_run(work, f"case{i}_{mode}", source)
            if code != 0 or "encode=0" not in out:
                failures.append(f"{fmt} {hex_} {mode}, unchanged: exit {code}\n{out}")
            if mode != "tagged":
                continue  # without the tag, the change may free or read the wrong case
            code, out = compile_run(work, f"case{i}_{mode}", source, ["change"])
            expected = (f"get=null " if getter else "") + f"encode={encoded}"
            if code != 0 or expected not in out:
                failures.append(f"{fmt} {hex_} {mode}, {change}: exit {code}, expected {expected}\n{out}")

    # the comments of the two settings
    if "A union holds the case that its case_of_* field names" not in tagged:
        failures.append("tagged: the comment on the tag is not in the header")
    if "case_of_" in omitted or "The case of a union is chosen by its condition" not in omitted:
        failures.append("omitted: a tag, or no comment on the condition")

    # --omit-union-tag: the size of a struct is that of the struct without the members case_of_*
    structs = sorted(set(re.findall(r"^struct (\w+) \{", tagged, re.M)))
    # the types only: the functions of the header read the tags
    types = tagged[:re.search(r"^(?!static )[A-Za-z_].*\) \{$", tagged, re.M).start()]
    stripped = re.sub(r"^\s+\w+ case_of_\w+;\n", "", types, flags=re.M)
    (work / "stripped.h").write_text(stripped)
    s_omitted = sizes(work, "omitted", omitted, structs)
    s_stripped = sizes(work, "stripped", stripped, structs)
    s_tagged = sizes(work, "tagged", tagged, structs)
    for s in structs:
        if s_omitted[s] != s_stripped[s]:
            failures.append(f"--omit-union-tag: sizeof(struct {s}) is {s_omitted[s]}, without the tags {s_stripped[s]}")
    grown = {s: (int(s_stripped[s]), int(s_tagged[s])) for s in structs if s_tagged[s] != s_stripped[s]}
    print(f"{len(structs)} structs, {len(grown)} larger with the tag: " + ", ".join(f"{s} {a}->{b}" for s, (a, b) in grown.items()))

    # two headers of the two settings in one program
    generate(work, "other", HERE / "other.bgn", ["--omit-union-tag"])
    body = """    size_t len; uint8_t* b = from_hex("0203616263", &len);
    DecoderInput in; FreeFunctionInput fi; inputs(b, len, &in, &fi);
    TwoCases v; memset(&v, 0, sizeof(v));
    Other w; memset(&w, 0, sizeof(w));
    int r = TwoCases_decode(&v, &in);
    TwoCases_free(&v, &fi);
    inputs(b, len, &in, &fi);
    r |= Other_decode(&w, &in);
    Other_free(&w, &fi);
    free(b);
    printf("decoded=%d\\n", r);
    return 0;"""
    source = program("tagged.h", body).replace('#include "tagged.h"\n', '#include "tagged.h"\n#include "other.h"\n')
    code, out = compile_run(work, "both", source)
    if code != 0 or "decoded=0" not in out:
        failures.append(f"the two settings in one program: exit {code}\n{out}")

    for f in failures:
        print("FAIL", f)
    print(f"{len(CASES)} cases, {len(failures)} failures" + (f", work directory {work}" if args.keep or failures else ""))
    if not args.keep and not failures:
        for p in sorted(work.iterdir()):
            p.unlink()
        work.rmdir()
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
