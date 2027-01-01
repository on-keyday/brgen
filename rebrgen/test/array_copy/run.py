#!/usr/bin/env python3
"""Checks that `a = b` copies an array and a format, in every language.

Each format of probe.bgn copies a value, changes one of the two, and checks the other. The formats
are decoded and encoded again: the encoded bytes must be the input, except for Input, which stores a 9
into a field: the encode gives the 9, and the bytes that were given to decode must still be the old ones.
The code of read_only.bgn, where nothing is changed after it is assigned, may have no copy in it.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/array_copy/run.py [-l ts,java,...] [-j N] [--tool-dir DIR] [--keep]
"""

import argparse
import concurrent.futures
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
sys.path.insert(0, str(HERE.parent / "large_array"))
import run as large_array  # noqa: E402  (the main program and the build of each language)

INPUTS = {
    "LocalStore": [1, 2, 1], "LocalAppend": [2, 1, 2, 2, 7], "SourceStore": [1, 2, 1], "SourceInCall": [1, 2, 1],
    "TwoAppends": [2, 1, 2, 4], "InLoop": [1, 2, 3], "Numbers": [0, 1, 0, 2, 0, 1], "Assigned": [1, 2, 5, 6, 1],
    "FieldToField": [1, 2, 5, 6, 1], "LocalToField": [1, 2, 5, 6, 1], "Whole": [1, 2, 3, 1], "StructArray": [1, 2, 3, 2],
    "ArrayOfStruct": [1, 2, 3, 4, 5, 6, 1], "Element": [1, 2, 3, 4, 5, 6, 1], "Appended": [1, 4, 5, 6, 1, 2, 3, 1],
    "Returned": [2, 1, 2, 1], "Parameter": [2, 1, 2, 2], "ParameterStore": [2, 1, 2, 1], "ParameterOfField": [2, 1, 2, 1],
    "VectorInFormat": [2, 1, 2, 1], "Branch": [1, 1, 2, 1], "Recursive": [1, 5, 0, 6, 5], "State": [2, 1, 2, 1],
    "RecursiveInner": [5, 1, 6, 0, 6], "VectorInVector": [1, 2, 3, 4, 3], "ArrayInArray": [2, 1, 2, 3, 4, 1], "ParameterNumber": [1, 3], "IntoItself": [5, 1, 6, 0, 16], "Conditional": [1, 1, 2, 3, 4, 1],
    "KeptAndChanged": [2, 1, 2, 1, 2, 1, 1, 1], "Input": [2, 1, 2, 1],
    # C frees the old value of a target that gets a value of its own (ValueSharing::assign_frees)
    "HeldByLocal": [2, 1, 2, 3, 4, 1], "Swap": [2, 1, 2, 3, 4, 1], "AssignInLoop": [2, 1, 2, 1, 2, 1],
    "AssignInArm": [2, 1, 2, 3, 4, 1], "FreedWhileHeld": [2, 1, 2, 1, 2, 1, 1], "OwnedToField": [2, 1, 2, 1, 2, 1],
    "ShortCircuit": [0, 1, 1, 1, 1], "FormatLocal": [2, 1, 2, 5],
}
# failing.bgn: only these languages have functions that can fail (ADR 0057); it also has `a = a`, which swift refuses, and a format with the map of an input, assigned whole
FAILING = {"Failing": [2, 1, 2, 1, 2, 1, 1, 1], "SelfAssign": [2, 1, 2, 1], "Mapped": [2, 1, 2, 2, 1, 2, 2]}
FAILING_LANGUAGES = ("go", "python", "c")

# what a copy looks like in the code; elixir has none, because no value of it ever changes
COPY = {
    "ts": r"brgen_copy|= new Uint8Array\((this|r|p|q)\b|\[\.\.\.", "java": r"bgnCopy|\.clone\(\)", "scala": r"bgnCopy|\.clone\(\)",
    "csharp": r"BgnCopy", "dart": r"_bgnCopy|= Uint8List\.fromList\((this|r|p|q)\b", "kotlin": r"bgnCopy|= \w+(\.\w+)*\.copyOf\(\)",
    "lua": r"(?<!function )_bgn\.(copy|clone)\(", "python": r"_bgn_copy|(=|return) bytearray\((self|r|p|q)\b", "ruby": r"_bgn_copy|\.dup\b",
    "php": r"unserialize", "swift": r"bgnCopy", "go": r"brgenCopy|\[:0:0\]", "hike": r"ebmCopy", "elixir": None,
    "ocaml": r"Bgn\.copy", "c": r"\bebm_(vector_copy|copy_\w+)\(",
    # `=` of Nim copies an object and a seq; bgnCopy is only for a format that holds itself (a ref)
    "nim": None,
    # a field and the value of a function of Odin have memory of their own, as nothing else frees it: a
    # store into a field and a return of a field copy. A variable that is only read is a view
    "odin": r"(?m)^\s*\w+: .* = .*\bclone\(",
    # `=` of D copies a struct and a fixed length array, and shares a slice and a pointer; the
    # calls in the runtime (bgnCopy itself) are not of the code
    "d": r"(?<!T )bgnCopy\((?!\*v\)|v[\[.])",
}



# C: one program with ASan and LSan. It first decodes and encodes again and again, with the n-th allocation
# (append, reserve, allocate, the encoder's reserve) failing (n = 1, 2, ...): what a failed decode or encode
# does not free is then a leak. Each block has a mark of what made it: A allocate, R a reserve of a copy or
# of the encoder, V an append. deallocate gets only A in a decode, and only R in an encode (a node that a copy
# made there). EBM_C_FAIL_AT=n: only the n-th allocation fails, and the error is printed.
# EBM_C_NO_DEALLOCATE=1: the FreeFunctionInput of the encode has no deallocate.
C_MAIN = r"""#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "p.h"

static long fail_at, calls;
static int quiet;
static char phase = 'D';  /* D decode, E encode, F free */
static int fails(void) { return fail_at && ++calls == fail_at; }
typedef struct { void* data; size_t size; size_t capacity; } Vec;

#define MARK 16
static void* marked(void* p, char mark) { if (!p) return NULL; *(char*)p = mark; return (char*)p + MARK; }
static char mark_of(void* p) { return *((char*)p - MARK); }
static void unmarked_free(void* p) { if (p) free((char*)p - MARK); }

static int grow_to(Vec* v, size_t size, size_t elem, char mark) {
    if (v->capacity == 0 && v->data) { fprintf(stderr, "a view is grown\n"); abort(); }
    if (v->capacity >= size) return 0;
    if (fails()) return -1;
    void* d = realloc(v->data ? (char*)v->data - MARK : NULL, size * elem + MARK);
    if (!d) return -1;
    v->data = marked(d, mark); v->capacity = size;
    return 0;
}
static int d_append(DecoderInput* self, VECTOR_OF(void)* vv, const void* e, size_t elem, const char* t) {
    (void)self; (void)t;
    Vec* v = (Vec*)vv;
    if (v->size >= v->capacity && grow_to(v, v->capacity ? v->capacity * 2 : 4, elem, 'V')) return -1;
    memcpy((char*)v->data + v->size * elem, e, elem);
    v->size++;
    return 0;
}
static int d_reserve(DecoderInput* self, VECTOR_OF(void)* v, size_t size, size_t elem) { (void)self; return grow_to((Vec*)v, size, elem, 'R'); }
static int e_reserve(EncoderInput* self, VECTOR_OF(void)* vv, size_t size, size_t elem) {
    (void)self;
    Vec* v = (Vec*)vv;
    if (v->capacity >= size) return 0;
    if (fails()) return -1;
    void* d = marked(malloc(size * elem + MARK), 'R');  /* a new block: the old one may be a view */
    if (!d) return -1;
    if (v->size) memcpy(d, v->data, v->size * elem);
    v->data = d; v->capacity = size;
    return 0;
}
static void* d_allocate(DecoderInput* self, size_t size) { (void)self; return fails() ? NULL : marked(malloc(size + MARK), 'A'); }
static void f_free(FreeFunctionInput* self, VECTOR_OF(void)* vv, size_t elem) {
    (void)self; (void)elem;
    Vec* v = (Vec*)vv;
    if (v->capacity != 0) unmarked_free(v->data);  /* capacity 0: a view, or empty */
}
#ifdef EBM_DEALLOCATE
static void f_deallocate(FreeFunctionInput* self, void* p) {
    (void)self;
    char mark = mark_of(p);
    if ((phase == 'D' && mark != 'A') || (phase == 'E' && mark != 'R') || (mark != 'A' && mark != 'R')) {
        fprintf(stderr, "deallocate got a block of %%c in %%c\n", mark, phase);
        abort();
    }
    unmarked_free(p);
}
#endif
static void last_error(const char* m) { if (!quiet) fprintf(stderr, "error: %%s\n", m); }

/* 1: encoded, 0: failed; *same: the output is the input */
#define RUN(F) \
    static int run_##F(const uint8_t* b, size_t len, int* same) { \
        FreeFunctionInput fi; memset(&fi, 0, sizeof(fi)); fi.free = f_free; \
        EBM_SET_DEALLOCATE(fi); \
        FreeFunctionInput efi = fi; \
        if (getenv("EBM_C_NO_DEALLOCATE")) EBM_NO_DEALLOCATE(efi); \
        DecoderInput in; memset(&in, 0, sizeof(in)); \
        in.data = b; in.data_end = b + len; in.append = d_append; in.reserve = d_reserve; \
        in.allocate = d_allocate; in.free_input = &fi; in.set_last_error = last_error; \
        F o; memset(&o, 0, sizeof(o)); \
        int ok = 0; \
        phase = 'D'; \
        if (F##_decode(&o, &in) == 0) { \
            size_t cap = len * 2 + 64; \
            EncoderInput out; memset(&out, 0, sizeof(out)); \
            out.data = (uint8_t*)malloc(cap); out.data_end = out.data + cap; \
            out.reserve = e_reserve; out.free_input = &efi; out.set_last_error = last_error; \
            phase = 'E'; \
            if (F##_encode(&o, &out) == 0) { ok = 1; *same = out.offset == len && memcmp(out.data, b, len) == 0; } \
            free(out.data); \
        } \
        phase = 'F'; \
        F##_free(&o, &fi); \
        return ok; \
    }
#ifdef EBM_DEALLOCATE
#define EBM_SET_DEALLOCATE(fi) (fi).deallocate = f_deallocate
#define EBM_NO_DEALLOCATE(fi) (fi).deallocate = NULL
#else
#define EBM_SET_DEALLOCATE(fi) (void)0
#define EBM_NO_DEALLOCATE(fi) (void)0
#endif
%(runs)s
int main(int argc, char** argv) {
    FILE* f = fopen(argv[2], "rb");
    static uint8_t b[4096];
    size_t len = fread(b, 1, sizeof(b), f);
    fclose(f);
    int (*run)(const uint8_t*, size_t, int*) = NULL;
%(cases)s
    if (!run) { fprintf(stderr, "no format %%s\n", argv[1]); return 2; }
    int same = 0;
    if (getenv("EBM_C_FAIL_AT")) {
        fail_at = atol(getenv("EBM_C_FAIL_AT"));
    }
    else {
        quiet = 1;
        for (fail_at = 1; fail_at < 100000; fail_at++) {
            calls = 0;
            run(b, len, &same);
            if (calls < fail_at) break;  /* no allocation failed: every one was tried */
        }
        fail_at = 0;
        quiet = 0;
    }
    calls = 0;
    if (!run(b, len, &same)) { printf("failed\n"); return 1; }
    printf("%%s\n", same ? "ok" : "DIFFERENT");
    return 0;
}
"""


def c():
    runs = "".join(f"RUN({f})\n" for f in large_array.FORMATS)
    cases = "".join(f'    if (strcmp(argv[1], "{f}") == 0) run = run_{f};\n' for f in large_array.FORMATS)
    return "p.h", {"main.c": C_MAIN % {"runs": runs, "cases": cases}}, [
        [large_array.tool("clang", "cc"), "-g", "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-o", "main", "main.c"]], ["./main"]


# C: the errors of the copies. format, environment, the text that the error has
C_ERRORS = [
    # g, which f calls, copies its parameter: the first allocation (the input is not copied when it is read)
    ("ParameterStore", {"EBM_C_FAIL_AT": "1"}, "error: ParameterStore.g: allocation failed"),
    ("TwoAppends", {"EBM_C_FAIL_AT": "1"}, "error: TwoAppends.f: allocation failed"),
    # a node that a copy makes in an encode is freed by deallocate
    ("IntoItself", {"EBM_C_NO_DEALLOCATE": "1"}, "error: EncoderInput.free_input has no deallocate to free a node that a copy makes"),
    # f is called only on the side of `||`, `&&`, `? :` and `elif` that is needed: with n == 0, nothing allocates
    ("ShortCircuit", {"EBM_C_FAIL_AT": "1"}, None, None),
    ("ShortCircuit", {"EBM_C_FAIL_AT": "1"}, "error: ShortCircuit.f: allocation failed", [1, 5, 1, 1, 1, 1]),
    ("ShortCircuit", {}, None, [1, 5, 1, 1, 1, 1]),
    # the input ends after the copy into x: the decode frees it (LeakSanitizer)
    ("FormatLocal", {}, "error: FormatLocal.b: input ends", [2, 1, 2]),
]


def c_errors(dir, work):
    """what is wrong with the errors of the copies of C, or "" """
    wrong = []
    for fmt, env, text, *data in C_ERRORS:
        input = work / fmt
        if data and data[0] is not None:
            input = pl.Path(dir) / f"{fmt}.other"
            input.write_bytes(bytes(data[0]))
        r = sp.run(["./main", fmt, input], cwd=dir, capture_output=True, text=True, timeout=60, env={**os.environ, **env})
        # text None: it passes, else it fails with the text
        if (r.stdout.split()[-1:] != ["ok"] or r.stderr.strip()) if text is None else (r.stdout.split()[-1:] != ["failed"] or text not in r.stderr.splitlines() or "Sanitizer" in r.stderr):
            wrong.append(f"{fmt} {env}: {r.stdout.strip()} {r.stderr.strip()[-300:]}")
    return "; ".join(wrong)


HARNESSES = {**large_array.LANGUAGES, "c": c}

def inputs_of(name):
    return {**INPUTS, **FAILING} if name in FAILING_LANGUAGES else INPUTS


def run_language(name, work, tool_dir, harness, check_copies=True):
    """{format: "" or what is wrong}, or one text if the code does not compile"""
    source, files, build, command = harness
    ebm = "failing.ebm" if name in FAILING_LANGUAGES else "p.ebm"
    dir = work / name
    dir.mkdir()
    flags = {"go": ["--package=main"], "elixir": ["--module-name", "Probe"]}.get(name, [])
    generated = sp.run([tool_dir / f"ebm2{name}", *flags, "-i", work / ebm], capture_output=True)
    if generated.returncode != 0:
        return "no code: " + generated.stderr.decode()[-2000:]
    (dir / source).parent.mkdir(exist_ok=True)
    (dir / source).write_bytes(generated.stdout)
    read_only = sp.run([tool_dir / f"ebm2{name}", *flags, "-i", work / "read_only.ebm"], check=True, capture_output=True).stdout.decode()
    if check_copies and COPY[name] and not re.search(COPY[name], generated.stdout.decode()):
        return "the pattern of a copy is not in the code"
    if check_copies and (found := [line.strip() for line in read_only.splitlines() if COPY[name] and re.search(COPY[name], line)]):
        return "copies what nothing changes: " + "; ".join(found)
    for file, text in files.items():
        (dir / file).write_text(text)
    for step in build:
        r = sp.run(step, cwd=dir, capture_output=True, text=True)
        if r.returncode != 0:
            return f"{' '.join(step)} failed\n{(r.stdout + r.stderr)[-3000:]}"
    results = {}
    for fmt in inputs_of(name):
        try:
            r = sp.run([*command, fmt, work / fmt], cwd=dir, capture_output=True, text=True, timeout=60)
        except sp.TimeoutExpired:
            results[fmt] = "does not end"
            continue
        # the main program compares what encode gives with the bytes that it gave to decode
        answer = r.stdout.split()[-1] if r.returncode == 0 and r.stdout.split() else "failed"
        expected = "DIFFERENT" if fmt == "Input" else "ok"
        if answer != expected:
            results[fmt] = "the input was changed" if fmt == "Input" and answer == "ok" else (answer + " " + r.stderr[-300:].strip().replace("\n", " ")).strip()
        else:
            results[fmt] = ""
    if name == "c":
        results["errors of copies"] = c_errors(dir, work)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(HARNESSES))
    parser.add_argument("-j", "--jobs", type=int, default=3)
    parser.add_argument("--tool-dir", type=lambda p: pl.Path(p).resolve(), default=WORK_DIR / "tool")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--no-copy-check", action="store_true", help="run the formats without looking for the pattern of a copy")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(args.tool_dir), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="array_copy_"))
    failed = []
    try:
        (work / "failing.bgn").write_text((HERE / "probe.bgn").read_text() + "\n" + (HERE / "failing.bgn").read_text())
        for source, ebm in ((HERE / "probe.bgn", "p.ebm"), (HERE / "read_only.bgn", "read_only.ebm"), (work / "failing.bgn", "failing.ebm")):
            sp.run([args.tool_dir / "ebmgen", "-i", source, "-o", work / ebm], check=True, capture_output=True)
        for fmt, data in {**INPUTS, **FAILING}.items():
            (work / fmt).write_bytes(bytes(data))
        names = args.languages.split(",")
        harnesses = {}
        for name in names:
            large_array.FORMATS = list(inputs_of(name))
            harnesses[name] = HARNESSES[name]()
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for name, results in zip(names, pool.map(lambda n: run_language(n, work, args.tool_dir, harnesses[n], not args.no_copy_check), names)):
                if isinstance(results, str):
                    print(f"{name}: {results}")
                    failed.append(name)
                    continue
                wrong = {fmt: text for fmt, text in results.items() if text}
                print(f"{name:7} {len(results) - len(wrong)}/{len(results)}", flush=True)
                for fmt, text in wrong.items():
                    print(f"    {fmt}: {text}")
                    failed.append(f"{name} {fmt}")
    finally:
        print(f"work directory: {work}") if args.keep else shutil.rmtree(work)
    print("failed: " + ", ".join(failed) if failed else "all passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
