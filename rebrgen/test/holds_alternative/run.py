#!/usr/bin/env python3
"""Checks that the getter of a field whose branch a state chooses looks at the branch the union holds (ADR 0089).

In probe.bgn, `a` is a u8 when `holds_state.x == 1 && kind == 1` and a u16 when only `holds_state.x == 1`.
The getter takes no state. Each language:

- reads `a` of an object that nothing was decoded into: none (no branch is held);
- decodes [2, 1, 2] with x = 1 (the later branch): 258;
- changes kind to 1, which the first branch names: still 258, the value the object holds (the getter
  that took the state of decode gave none here, see "これは X を意味しない" in the ADR);
- decodes [1, 7] with x = 1 (the first branch): 7;
- decodes [2] with x = 0 (no branch): none.

Each decode is into a new object. Besides the default form, it checks the forms of a union that does not tell
which branch it holds by itself: C and LLVM with --omit-union-tag keep the tag of this union, TypeScript has $kind in
the object of each arm (with --omit-union-tag, in those of this union), and Go with config.go.union = "noheap" has caseOf.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/holds_alternative/run.py [-l c,c-omit,llvm,llvm-omit,go,go-noheap,rust,python,ts,ts-omit,zig,hike,hike-omit,systemverilog] [-j N] [--keep] [--ebmgen PATH]
"""

import argparse
import concurrent.futures
import os
import re
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent

# (what is done, what the getter gives)
STEPS = [
    ("a new object", None),
    ("decode [2, 1, 2] with x = 1", 258),
    ("then kind = 1", 258),
    ("decode [1, 7] with x = 1", 7),
    ("decode [2] with x = 0", None),
]
# (bytes, x) of the decodes of the steps 1, 3 and 4
DECODES = {1: ([2, 1, 2], 1), 3: ([1, 7], 1), 4: ([2], 0)}


def program_c():
    def dec(i):
        data, x = DECODES[i]
        return (f"    {{ static const uint8_t b[] = {{{', '.join(map(str, data))}}}; H v; memset(&v, 0, sizeof v); HoldsState s = {{{x}}};"
                f" DecoderInput in; memset(&in, 0, sizeof in); in.data = b; in.data_end = b + sizeof b;"
                f" if (H_decode_impl(&v, &in, &s) != 0) {{ printf(\"decode failed\\n\"); return 1; }} SHOW({i}, H_get_a(&v));")
    lines = ['#include <stdio.h>', '#include <string.h>', '#include <stdbool.h>', '#include <stdint.h>',
             '#define EBM_FUNCTION_PROLOGUE() do {} while (0)', '#define EBM_FUNCTION_EPILOGUE() do {} while (0)',
             '#include "probe.h"',
             '#define SHOW(i, g) do { if ((g).has_value) printf("CASE %d %d\\n", i, (int)(g).value); else printf("CASE %d none\\n", i); } while (0)',
             'int main(void) {',
             '    { H v; memset(&v, 0, sizeof v); SHOW(0, H_get_a(&v)); }',
             dec(1) + " v.kind = 1; SHOW(2, H_get_a(&v)); }",
             dec(3) + " }",
             dec(4) + " }",
             "    return 0;", "}"]
    return "probe.h", {"main.c": lines}, [["clang", "-std=gnu17", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-unused-function", "-Werror", "main.c", "-o", "main"], ["./main"]]


def program_llvm():
    def dec(i):
        data, x = DECODES[i]
        return (f"    {{ static uint8_t b[] = {{{', '.join(map(str, data))}}}; _Alignas(16) unsigned char v[64]; memset(v, 0, sizeof v); uint8_t s = {x};"
                f" Stream in = {{b, sizeof b, 0}}; if (H_decode_impl(v, &in, &s) != 0) {{ printf(\"decode failed\\n\"); return 1; }} SHOW({i}, v);")
    lines = ['#include <stdio.h>', '#include <string.h>', '#include <stdbool.h>', '#include <stdint.h>', '#include <stddef.h>',
             'typedef struct { uint8_t* data; size_t limit; size_t offset; } Stream;',
             'int H_decode_impl(void*, Stream*, void*); bool H_get_a(void*, uint16_t*);',
             '#define SHOW(i, v) do { uint16_t g; if (H_get_a(v, &g)) printf("CASE %d %d\\n", i, (int)g); else printf("CASE %d none\\n", i); } while (0)',
             'int main(void) {',
             '    { _Alignas(16) unsigned char v[64]; memset(v, 0, sizeof v); SHOW(0, v); }',
             dec(1) + " v[0] = 1; SHOW(2, v); }",  # kind is the first slot of H
             dec(3) + " }",
             dec(4) + " }",
             "    return 0;", "}"]
    return "probe.ll", {"main.c": lines}, [["clang", "-O0", "-w", "probe.ll", "main.c", "-o", "main"], ["./main"]]


def program_go():
    def dec(i):
        data, x = DECODES[i]
        return f"dec([]byte{{{', '.join(map(str, data))}}}, {x})"
    lines = ['package main', '', 'import "fmt"', '',
             'func show(i int, g *uint16) {', '\tif g == nil {', '\t\tfmt.Printf("CASE %d none\\n", i)', '\t} else {', '\t\tfmt.Printf("CASE %d %d\\n", i, *g)', '\t}', '}', '',
             'func dec(b []byte, x uint8) *H {', '\th := &H{}', '\toff := 0',
             '\tif err := h.DecodeSlice_impl(b, &off, &HoldsState{X: x}); err != nil {', '\t\tpanic(err)', '\t}', '\treturn h', '}', '',
             'func main() {', '\tshow(0, (&H{}).A())', f'\th := {dec(1)}', '\tshow(1, h.A())', '\th.Kind = 1', '\tshow(2, h.A())',
             f'\tshow(3, {dec(3)}.A())', f'\tshow(4, {dec(4)}.A())', '}']
    env = {"GOFLAGS": "-mod=mod"}
    return "probe.go", {"main.go": lines, "go.mod": ["module probe", "", "go 1.24"]}, [(["go", "vet", "."], env), (["go", "build", "-o", "main", "."], env), ["./main"]]


def program_rust():
    def dec(i):
        data, x = DECODES[i]
        return f"dec(&[{', '.join(map(str, data))}], {x})"
    lines = ["fn show(i: usize, g: Option<u16>) {", '    match g { Some(v) => println!("CASE {} {}", i, v), None => println!("CASE {} none", i) }', "}",
             "fn dec(b: &[u8], x: u8) -> H {", "    let mut h = H::default();", "    let mut r = b;",
             "    h.decode_impl(&mut r, &mut HoldsState { x }).expect(\"decode\");", "    h", "}",
             "fn main() {", "    show(0, H::default().a());", f"    let mut h = {dec(1)};", "    show(1, h.a());", "    h.kind = 1;", "    show(2, h.a());",
             f"    show(3, {dec(3)}.a());", f"    show(4, {dec(4)}.a());", "}"]
    return "main.rs", {"_append": lines}, [["rustc", "--edition", "2021", "-A", "warnings", "main.rs", "-o", "main"], ["./main"]]


def program_python():
    def dec(i):
        data, x = DECODES[i]
        return f"dec(bytes([{', '.join(map(str, data))}]), {x})"
    lines = ["import io", "import probe", "def show(i, g):", "    print('CASE', i, 'none' if g is None else g)",
             "def dec(b, x):", "    h = probe.H()", "    s = probe.HoldsState()", "    s.x = x", "    h.decode_impl(io.BytesIO(b), s)", "    return h",
             "show(0, probe.H().a)", f"h = {dec(1)}", "show(1, h.a)", "h.kind = 1", "show(2, h.a)", f"show(3, {dec(3)}.a)", f"show(4, {dec(4)}.a)"]
    return "probe.py", {"main.py": lines}, [[sys.executable, "main.py"]]


def program_ts():
    def dec(i):
        data, x = DECODES[i]
        return f"dec([{', '.join(map(str, data))}], {x})"
    lines = ["import * as m from './probe.ts';",
             "function show(i: number, g: number | null) { console.log(`CASE ${i} ${g === null || g === undefined ? 'none' : g}`); }",
             "function dec(b: number[], x: number): m.H {", "    const view = new DataView(new Uint8Array(b).buffer);",
             "    return m.H_decode_impl({ view, offset: 0 }, { x });", "}",
             "show(0, m.H_get_a({ kind: 0 }));", f"const h = {dec(1)};", "show(1, m.H_get_a(h));", "h.kind = 1;", "show(2, m.H_get_a(h));",
             f"show(3, m.H_get_a({dec(3)}));", f"show(4, m.H_get_a({dec(4)}));"]
    return "probe.ts", {"main.ts": lines, "package.json": ['{"type": "module"}']}, [["node", "--experimental-strip-types", "--no-warnings", "main.ts"]]


def program_zig():
    def dec(i):
        data, x = DECODES[i]
        return f"dec(&[_]u8{{ {', '.join(map(str, data))} }}, {x})"
    lines = ['const std = @import("std");', 'const probe = @import("probe.zig");',
             "fn show(i: usize, g: ?u16) void {",
             '    if (g) |v| { std.debug.print("CASE {d} {d}\\n", .{ i, v }); } else { std.debug.print("CASE {d} none\\n", .{i}); }', "}",
             "fn dec(b: []const u8, x: u8) probe.H {", "    var h = probe.H{};", "    var stream = std.io.fixedBufferStream(b);", "    var s = probe.HoldsState{ .x = x };",
             "    h.decode_impl(stream.reader(), std.heap.page_allocator, &s) catch @panic(\"decode\");", "    return h;", "}",
             "pub fn main() void {", "    var n = probe.H{};", "    show(0, n.a());", f"    var h = {dec(1)};", "    show(1, h.a());", "    h.kind = 1;", "    show(2, h.a());",
             f"    var h3 = {dec(3)};", "    show(3, h3.a());", f"    var h4 = {dec(4)};", "    show(4, h4.a());", "}"]
    return "probe.zig", {"main.zig": lines}, [["zig", "build-exe", "main.zig", "--cache-dir", "zig-cache", "--global-cache-dir", "zig-cache"], ["./main"]]


def hikec():
    if os.environ.get("HIKEC"):
        return os.environ["HIKEC"]
    root = os.environ.get("HIKE_ROOT")
    if root and (pl.Path(root) / "hikec").exists():
        return str(pl.Path(root) / "hikec")
    return shutil.which("hikec") or str(WORK_DIR / "src" / "ebmcg" / "ebm2hike" / ".hike-lang" / "hikec")


def program_hike():
    # no printf in hike: each step writes 3 bytes (1 and the value, or 0), printed by the last command
    def dec(i):
        data, x = DECODES[i]
        sets = "".join(f"\tb{i}[{k}] = {v}\n" for k, v in enumerate(data))
        return (f"\tb{i} := make([]byte, {len(data)})\n{sets}\tvar d{i} ebmDecoder = ebmNewDecoder(b{i})\n"
                f"\tvar s{i} HoldsState\n\ts{i}.X = {x}\n\tvar h{i} HType\n\th{i}.DecodeImpl(&d{i}, &s{i})\n")
    lines = ["package main", "",
             "func fopen(filename string, mode string) *byte", "func fclose(stream *byte) int",
             "func fwrite(ptr *byte, size int, nmemb int, stream *byte) int", "",
             "func show(fp *byte, g *uint16) {", "\tvar b [3]byte", "\tif g != nil {", "\t\tb[0] = 1", "\t\tb[1] = byte(*g >> 8)", "\t\tb[2] = byte(*g)", "\t}",
             "\tfwrite(&b[0], 1, 3, fp)", "}", "",
             "func main() int {", '\tfp := fopen("out.bin", "wb")', "\tvar h0 HType", "\tshow(fp, h0.A())",
             dec(1) + "\tshow(fp, h1.A())\n\th1.Kind = 1\n\tshow(fp, h1.A())",
             dec(3) + "\tshow(fp, h3.A())", dec(4) + "\tshow(fp, h4.A())",
             "\tfclose(fp)", "\treturn 0", "}"]
    show = ("import sys\nb = open('out.bin', 'rb').read()\n"
            "for i, at in enumerate(range(0, len(b), 3)):\n"
            "    print('CASE', i, (b[at + 1] << 8 | b[at + 2]) if b[at] else 'none')\n")
    return "generated.hike", {"main.hike": lines}, [[hikec(), "build", "-o", "main", "generated.hike", "main.hike"], ["./main"], [sys.executable, "-c", show]]


# language -> (generator, its options, the .bgn, the program)
def program_systemverilog():
    # A value of SystemVerilog has no "none": the getter gives 0 then (ADR 0086). None is a union field
    # that holds no branch; the name of the field is the one in the generated class (`BgnAny <name>;`).
    def dec(i):
        data, x = DECODES[i]
        items = ", ".join(f"8'd{b}" for b in data)
        return "dec('{" + items + "}, " + str(x) + ")"
    lines = ["module main;",
             "    function automatic probe::H dec(byte unsigned b[$], byte unsigned x);",
             "        probe::H h = new;", "        probe::HoldsState s = new;", "        probe::BgnReader r = new;", "        probe::BgnError e;",
             "        r.data = b;", "        s.x = x;", "        e = h.decode_impl(r, s);", "        if (e != null) $display(\"%s\", e.msg);", "        return h;",
             "    endfunction",
             "    function automatic void show(int i, probe::H h);",
             "        if (h.UNION_FIELD == null) $display(\"CASE %0d none\", i);", "        else $display(\"CASE %0d %0d\", i, h.get_a());",
             "    endfunction",
             "    initial begin",
             "        automatic probe::H h;",
             "        h = new;", "        show(0, h);", f"        h = {dec(1)};", "        show(1, h);", "        h.kind = 1;", "        show(2, h);",
             f"        show(3, {dec(3)});", f"        show(4, {dec(4)});",
             "        $finish(0);",
             "    end",
             "endmodule"]
    return "probe.sv", {"main.sv": lines}, [["verilator", "--binary", "-j", "2", "-Wno-WIDTH", "-Wno-UNSIGNED", "-Wno-CMPCONST", "-Wno-SHORTREAL",
                                            "--top-module", "main", "--Mdir", "obj", "-o", "main", "probe.sv", "main.sv"], ["./obj/main"]]


PROGRAMS = {
    "c": ("c", [], "probe.bgn", program_c),
    "c-omit": ("c", ["--omit-union-tag"], "probe.bgn", program_c),
    "llvm": ("llvm", [], "probe.bgn", program_llvm),
    "llvm-omit": ("llvm", ["--omit-union-tag"], "probe.bgn", program_llvm),
    "go": ("go", [], "probe.bgn", program_go),
    "go-noheap": ("go", [], "probe_noheap.bgn", program_go),
    "rust": ("rust", [], "probe.bgn", program_rust),
    "python": ("python", [], "probe.bgn", program_python),
    "ts": ("ts", [], "probe.bgn", program_ts),
    "ts-omit": ("ts", ["--omit-union-tag"], "probe.bgn", program_ts),
    "zig": ("zig", [], "probe.bgn", program_zig),
    "hike": ("hike", [], "probe.bgn", program_hike),
    # the union whose case a state chooses keeps caseOf
    "hike-omit": ("hike", ["--omit-union-tag"], "probe.bgn", program_hike),
    "systemverilog": ("systemverilog", ["--package-name=probe"], "probe.bgn", program_systemverilog),
}


def run(lang, work, ebms):
    dir = work / lang
    dir.mkdir()
    generator, options, bgn, program = PROGRAMS[lang]
    source, files, commands = program()
    r = sp.run([WORK_DIR / "tool" / f"ebm2{generator}", "-i", ebms[bgn], *options], capture_output=True)
    if r.returncode != 0:
        return [f"== {lang}: ebm2{generator} failed (exit {r.returncode})\n{r.stderr.decode()[-3000:]}"], 1
    if "_append" in files:
        (dir / source).write_text(r.stdout.decode() + "\n" + "\n".join(files.pop("_append")) + "\n")
    else:
        (dir / source).write_bytes(r.stdout)
    for name, lines in files.items():
        text = "\n".join(lines) + "\n"
        if lang == "systemverilog":
            # the union field of H: the first `BgnAny <name>;` of class H
            code = r.stdout.decode()
            text = text.replace("UNION_FIELD", re.search(r"class H extends BgnAny;\s*(?:\w+ \w+;\s*)*?BgnAny (\w+);", code).group(1))
        (dir / name).write_text(text)
    out = ""
    for step in commands:
        command, env = step if isinstance(step, tuple) else (step, {})
        r = sp.run(command, cwd=dir, capture_output=True, text=True, env={**os.environ, "GOCACHE": str(dir / "gocache"), **env})
        if r.returncode != 0:
            return [f"== {lang}: {' '.join(map(str, command))} failed (exit {r.returncode})\n{r.stdout[-3000:]}{r.stderr[-3000:]}"], 1
        out = r.stdout + r.stderr  # zig prints with std.debug.print
    got = {}
    for line in out.splitlines():
        if line.startswith("CASE "):
            _, i, value = line.split(" ", 2)
            got[int(i)] = None if value == "none" else int(value)
    lines = []
    fails = 0
    for i, (what, want) in enumerate(STEPS):
        passed = i in got and got[i] == want
        fails += not passed
        shown = "-" if i not in got else "none" if got[i] is None else got[i]
        lines.append(f"{lang:10} {what:30} want={'none' if want is None else want} got={shown} {'PASS' if passed else 'FAIL'}")
    return lines, fails


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(PROGRAMS))
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--ebmgen", default=str(WORK_DIR / "tool" / "ebmgen"), help="the ebmgen to test (default: tool/ebmgen)")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="holds_alternative_"))
    failed = []
    try:
        languages = args.languages.split(",")
        ebms = {}
        for bgn in sorted({PROGRAMS[lang][2] for lang in languages}):
            ebms[bgn] = work / (bgn + ".ebm")
            sp.run([args.ebmgen, "-i", HERE / bgn, "-o", ebms[bgn]], check=True, capture_output=True)
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for lang, (lines, fails) in zip(languages, pool.map(lambda lang: run(lang, work, ebms), languages)):
                print("\n".join(lines))
                if fails:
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
