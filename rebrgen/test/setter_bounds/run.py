#!/usr/bin/env python3
"""Checks the setters of the fields of bit groups.

unictest only decodes and encodes again, where every value fits in its field, so it
does not see what a setter does with a value that does not fit. This generates
probe.bgn for each language that has such setters, calls them with the values in
CASES, and checks that a value that does not fit fails and leaves the field as it was.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/setter_bounds/run.py [-l c,llvm,go,rust] [--keep]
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
LANGUAGES = ["c", "llvm", "go", "rust"]

# (field, value to set, the setter succeeds, value of the field afterwards)
# The fields are in probe.bgn. Each line starts from the state the line before left.
CASES = [
    ("a", 7, True, 7),
    ("a", 8, False, 7),
    ("a", 255, False, 7),
    ("b", 15, True, 15),
    ("b", -16, True, -16),
    ("b", 16, False, -16),
    ("b", -17, False, -16),
    ("b", 127, False, -16),
    ("b", -128, False, -16),
    ("flag", 1, True, 1),
    ("flag", 2, False, 1),
    ("e", 5, True, 5),
    ("e", 7, True, 7),
    ("e", 8, False, 7),
    ("c", 15, True, 15),
    ("c", 16, False, 15),
    ("q", 255, True, 255),
    # the arm of a union folded into one word: only Go and Rust fold it
    ("tag", 0, True, 0),
    ("x", 127, True, 127),
    ("x", 128, False, 127),
    ("x", 255, False, 127),
    ("y", 1, False, 127),  # tag is 0: y is not the arm, x keeps its value
]
FOLDED = {"tag", "x", "y"}
C_TYPES = {"b": "int8_t", "e": "E"}


def c_body(calls) -> str:
    lines = ["static int fails = 0;",
             "#define T(name, call, want_ok, get, want) do { bool ok_ = (call); long long v_ = (long long)(get); "
             "bool good_ = ok_ == (want_ok) && v_ == (long long)(want); fails += !good_; "
             'printf("%-16s ok=%d value=%lld %s\\n", name, ok_, v_, good_ ? "PASS" : "FAIL"); } while (0)',
             "int main(void) {"]
    lines += calls
    lines += ['    printf("fails=%d\\n", fails);', "    return fails != 0;", "}"]
    return "\n".join(lines) + "\n"


def c_calls(cast_enum: bool):
    out = []
    for f, v, ok, want in CASES:
        if f in FOLDED:
            continue
        arg = f"({C_TYPES[f]}){v}" if f in C_TYPES and (f != "e" or cast_enum) else str(v)
        out.append(f'    T("set_{f}({v})", P_set_{f}(p, {arg}), {int(ok)}, P_get_{f}(p), {want});')
    return out


def run_c(dir: pl.Path, ebm: pl.Path) -> list:
    gen = dir / "probe.h"
    gen.write_bytes(generate("c", ebm))
    main = dir / "main.c"
    main.write_text("#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <stdbool.h>\n"
                    "#define EBM_FUNCTION_PROLOGUE() do {} while (0)\n#define EBM_FUNCTION_EPILOGUE() do {} while (0)\n"
                    '#include "probe.h"\n' +
                    c_body(["    P p_; memset(&p_, 0, sizeof p_); P* p = &p_;"] + c_calls(True)))
    return [["clang", "-std=gnu17", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-unused-function", "-Werror",
             main, "-o", dir / "main"], [dir / "main"]]


def run_llvm(dir: pl.Path, ebm: pl.Path) -> list:
    gen = dir / "probe.ll"
    gen.write_bytes(generate("llvm", ebm))
    decls = "".join(f"bool P_set_{f}(void*, {C_TYPES.get(f, 'uint8_t') if f != 'e' else 'uint8_t'}); "
                    f"{C_TYPES.get(f, 'uint8_t') if f != 'e' else 'uint8_t'} P_get_{f}(void*);\n"
                    for f in dict.fromkeys(c for c, *_ in CASES if c not in FOLDED))
    main = dir / "main.c"
    main.write_text("#include <stdio.h>\n#include <stdint.h>\n#include <stdbool.h>\n#include <string.h>\n" + decls +
                    c_body(["    _Alignas(16) unsigned char p[256]; memset(p, 0, sizeof p);"] + c_calls(False)))
    return [["clang", "-O0", "-w", gen, main, "-o", dir / "main"], [dir / "main"]]


def run_go(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.go").write_bytes(generate("go", ebm))
    (dir / "go.mod").write_text("module probe\n\ngo 1.24\n")
    calls = []
    for f, v, ok, want in CASES:
        name = f.capitalize()
        if f in ("flag", "tag"):
            # the exported setter takes a bool; the unexported one takes the integer
            setter, get = f"set{name}", f"b2i(p.{name}())"
        elif f in ("x", "y"):
            setter, get = f"Set{name}", "int64(*p.X())"
        else:
            setter, get = f"Set{name}", f"int64(p.{name}())"
        calls.append(f'\tt("set_{f}({v})", p.{setter}({v}), {str(ok).lower()}, {get}, {want})')
    (dir / "main.go").write_text(
        'package main\n\nimport "fmt"\n\nvar fails = 0\n\n'
        "func b2i(b bool) int64 {\n\tif b {\n\t\treturn 1\n\t}\n\treturn 0\n}\n\n"
        "func t(name string, ok bool, wantOk bool, v int64, want int64) {\n"
        "\tgood := ok == wantOk && v == want\n\tif !good {\n\t\tfails++\n\t}\n"
        '\tresult := "PASS"\n\tif !good {\n\t\tresult = "FAIL"\n\t}\n'
        '\tfmt.Printf("%-16s ok=%v value=%d %s\\n", name, ok, v, result)\n}\n\n'
        "func main() {\n\tp := &P{}\n" + "\n".join(calls) +
        '\n\tfmt.Printf("fails=%d\\n", fails)\n\tif fails != 0 {\n\t\tpanic("setter bounds")\n\t}\n}\n')
    env = {"GOFLAGS": "-mod=mod", "GOCACHE": str(dir / "gocache")}
    return [(["go", "vet", "."], env), (["go", "build", "-o", "main", "."], env), [dir / "main"]]


def run_rust(dir: pl.Path, ebm: pl.Path) -> list:
    generated = generate("rust", ebm).decode()
    calls = []
    for f, v, ok, want in CASES:
        if f in ("flag", "tag"):
            setter, get = f"set_{f}_raw({v})", f"p.{f}() as i64"
        elif f == "e":
            setter, get = f"set_e(E::from({v}u8))", "u8::from(p.e()) as i64"
        elif f in ("x", "y"):
            setter, get = f"set_{f}({v})", "p.x().unwrap() as i64"
        else:
            setter, get = f"set_{f}({v})", f"p.{f}() as i64"
        calls.append(f'    let r = p.{setter}; t(&mut fails, "set_{f}({v})", r.is_ok(), {str(ok).lower()}, {get}, {want});')
    (dir / "main.rs").write_text(
        generated + "\nfn t(fails: &mut i32, name: &str, ok: bool, want_ok: bool, v: i64, want: i64) {\n"
        "    let good = ok == want_ok && v == want;\n    if !good {\n        *fails += 1;\n    }\n"
        '    println!("{:<16} ok={} value={} {}", name, ok, v, if good { "PASS" } else { "FAIL" });\n}\n'
        "fn main() {\n    let mut fails = 0;\n    let mut p = P::default();\n" + "\n".join(calls) +
        '\n    println!("fails={}", fails);\n    std::process::exit(if fails != 0 { 1 } else { 0 });\n}\n')
    return [["rustc", "--edition", "2021", "-A", "warnings", dir / "main.rs", "-o", dir / "main"], [dir / "main"]]


RUNNERS = {"c": run_c, "llvm": run_llvm, "go": run_go, "rust": run_rust}


def generate(lang: str, ebm: pl.Path) -> bytes:
    return sp.run([WORK_DIR / "tool" / f"ebm2{lang}", "-i", ebm], check=True, capture_output=True).stdout


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(LANGUAGES))
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="setter_bounds_"))
    failed = []
    try:
        ebm = work / "probe.ebm"
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", HERE / "probe.bgn", "-o", ebm], check=True, capture_output=True)
        for lang in args.languages.split(","):
            dir = work / lang
            dir.mkdir()
            ok = True
            for step in RUNNERS[lang](dir, ebm):
                command, env = step if isinstance(step, tuple) else (step, {})
                r = sp.run(command, cwd=dir, capture_output=True, text=True, env={**os.environ, **env})
                if r.returncode != 0:
                    print(f"== {lang}: {' '.join(map(str, command))} failed\n{r.stdout}{r.stderr}")
                    ok = False
                    break
                if command[0] == dir / "main":
                    print(f"== {lang}\n{r.stdout}", end="")
            if not ok:
                failed.append(lang)
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    print("failed: " + ", ".join(failed) if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
