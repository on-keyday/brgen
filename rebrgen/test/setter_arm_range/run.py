#!/usr/bin/env python3
"""Checks the setter of a union property whose arms are narrower than the property (ADR 0072).

In probe.bgn, `x` is u8 when t is 1 and u16 when t is 2, so the setter takes a u16. A value that
does not fit in the arm that t selects must be refused (false / Err / ValueError, as the setter
of each language refuses; the ValueError of Python says that the value does not fit), store nothing, and not switch the arm: the getter still gives what it
gave before (nothing, before the first value). `s` does the same for i8 / i16, and `f` for
f32 / f64, where a finite value that becomes infinite in an f32 is refused, as encode does.

unictest only decodes and encodes again, where every value fits, so it does not see this.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/setter_arm_range/run.py [-l c,llvm,go,rust,python,ruby,lua,php,ts,zig,zig-fast] [-j N] [--keep] [--ebmgen PATH]
"""

import argparse
import concurrent.futures
import math
import os
import pathlib as pl
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent

NONE = None
# (property, value, the setter succeeds, what the getter gives afterwards); ("t", n) sets t.
# Each line starts from the state the line before left.
STEPS = [
    ("t", 1),
    ("x", 300, False, NONE),  # nothing stored: the arm is not made
    ("x", 200, True, 200),
    ("x", 300, False, 200),
    ("x", 255, True, 255),
    ("s", -129, False, NONE),
    ("s", -128, True, -128),
    ("s", 128, False, -128),
    ("s", 127, True, 127),
    ("f", 1e39, False, NONE),
    ("f", 1.5, True, 1.5),
    ("f", -1e39, False, 1.5),
    ("f", 3.4028234663852886e38, True, 3.4028234663852886e38),  # the largest f32
    ("t", 2),
    ("x", 300, True, 300),
    ("s", -129, True, -129),
    ("f", 1e39, True, 1e39),
]
# languages that keep every arm in the struct and do not know which one holds a value: before
# the first value the getter gives 0 (none now: LLVM knows it by the tag of the union)
ZERO_ARMS = set()
C_TYPES = {"x": "uint16_t", "s": "int16_t", "f": "double"}


def calls():
    """(index, property, value) of each setter call, and the t assignments in between"""
    for i, step in enumerate(STEPS):
        yield i, step[0], step[1]


def lit(v, lang="c"):
    if isinstance(v, float):
        return repr(v) if lang != "c" else repr(v)
    return str(v)


def program_c():
    lines = ['#include <stdio.h>', '#include <string.h>', '#include <stdbool.h>', '#include <stdint.h>',
             '#define EBM_FUNCTION_PROLOGUE() do {} while (0)', '#define EBM_FUNCTION_EPILOGUE() do {} while (0)',
             '#include "probe.h"',
             '#define SHOW(i, ok, g) do { if ((g).has_value) printf("CASE %d %d %.17g\\n", i, (int)(ok), (double)(g).value); else printf("CASE %d %d none\\n", i, (int)(ok)); } while (0)',
             'int main(void) {', '    P p_; memset(&p_, 0, sizeof p_); P* p = &p_;']
    for i, prop, v in calls():
        if prop == "t":
            lines.append(f"    p->t = {v};")
        else:
            lines.append(f"    {{ bool ok = P_set_{prop}(p, ({C_TYPES[prop]}){lit(v)}); SHOW({i}, ok, P_get_{prop}(p)); }}")
    lines += ["    return 0;", "}"]
    return "probe.h", {"main.c": lines}, [["clang", "-std=gnu17", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-unused-function", "-Werror", "main.c", "-o", "main"], ["./main"]]


def program_llvm():
    lines = ['#include <stdio.h>', '#include <string.h>', '#include <stdbool.h>', '#include <stdint.h>',
             'bool P_set_x(void*, uint16_t); bool P_get_x(void*, uint16_t*);',
             'bool P_set_s(void*, int16_t); bool P_get_s(void*, int16_t*);',
             'bool P_set_f(void*, double); bool P_get_f(void*, double*);',
             'int main(void) {', '    _Alignas(16) unsigned char p[256]; memset(p, 0, sizeof p);']
    for i, prop, v in calls():
        if prop == "t":
            lines.append(f"    p[0] = {v};")
        else:
            lines.append(f"    {{ bool ok = P_set_{prop}(p, ({C_TYPES[prop]}){lit(v)}); {C_TYPES[prop]} g; "
                         f'if (P_get_{prop}(p, &g)) printf("CASE {i} %d %.17g\\n", ok, (double)g); else printf("CASE {i} %d none\\n", ok); }}')
    lines += ["    return 0;", "}"]
    return "probe.ll", {"main.c": lines}, [["clang", "-O0", "-w", "probe.ll", "main.c", "-o", "main"], ["./main"]]


def program_go():
    lines = ['package main', '', 'import "fmt"', '',
             'func show[T int16 | uint16 | float64](i int, ok bool, g *T) {',
             '\tif g == nil {', '\t\tfmt.Printf("CASE %d %v none\\n", i, ok)', '\t} else {', '\t\tfmt.Printf("CASE %d %v %v\\n", i, ok, float64(*g))', '\t}', '}', '',
             'func main() {', '\tp := &P{}']
    for i, prop, v in calls():
        if prop == "t":
            lines.append(f"\tp.T = {v}")
        else:
            lines.append(f"\tshow({i}, p.Set{prop.upper()}({lit(v)}), p.{prop.upper()}())")
    lines.append("}")
    env = {"GOFLAGS": "-mod=mod"}
    return "probe.go", {"main.go": lines, "go.mod": ["module probe", "", "go 1.24"]}, [(["go", "build", "-o", "main", "."], env), ["./main"]]


def program_rust():
    lines = ["fn show<T: Into<f64>>(i: usize, ok: bool, g: Option<T>) {",
             '    match g { Some(v) => println!("CASE {} {} {:?}", i, ok, v.into()), None => println!("CASE {} {} none", i, ok) }', "}",
             "fn main() {", "    let mut p = P::default();"]
    for i, prop, v in calls():
        if prop == "t":
            lines.append(f"    p.t = {v};")
        else:
            arg = f"{v:e}f64".replace("e+", "e") if prop == "f" else str(v)
            lines.append(f"    let ok = p.set_{prop}({arg}).is_ok(); show({i}, ok, p.{prop}());")
    lines.append("}")
    return "main.rs", {"_append": lines}, [["rustc", "--edition", "2021", "-A", "warnings", "main.rs", "-o", "main"], ["./main"]]


def program_python():
    lines = ["import probe", "o = probe.P()", "def t(i, prop, v):", "    try:", "        setattr(o, prop, v)", "        ok = True",
             "    except ValueError as e:", "        ok = False",
             "        if not str(e).startswith(prop + ': the value does not fit'):", "            print('CASE', i, 'wrong-reason', repr(str(e)))", "            return", "    g = getattr(o, prop)", "    print('CASE', i, ok, 'none' if g is None else repr(float(g)))"]
    for i, prop, v in calls():
        lines.append(f"o.t = {v}" if prop == "t" else f"t({i}, '{prop}', {lit(v)})")
    return "probe.py", {"main.py": lines}, [[sys.executable, "main.py"]]


def program_ruby():
    lines = ["require_relative 'probe'", "o = P.new", "def t(o, i, prop, v)", "  ok = o.send(\"set_#{prop}\", v)", "  g = o.send(prop)",
             "  puts \"CASE #{i} #{ok} #{g.nil? ? 'none' : g.to_f}\"", "end"]
    for i, prop, v in calls():
        lines.append(f"o.t = {v}" if prop == "t" else f"t(o, {i}, '{prop}', {lit(v)})")
    return "probe.rb", {"main.rb": lines}, [["ruby", "main.rb"]]


def program_lua():
    lines = ["local m = dofile('probe.lua')", "local o = m.P.new()", "local function t(i, prop, v)", "    local ok = o['set_' .. prop](o, v)",
             "    local g = o[prop](o)", "    print('CASE ' .. i .. ' ' .. tostring(ok) .. ' ' .. (g == nil and 'none' or string.format('%.17g', g)))", "end"]
    for i, prop, v in calls():
        lines.append(f"o.t = {v}" if prop == "t" else f"t({i}, '{prop}', {lit(v)})")
    lua = shutil.which("lua5.4") or shutil.which("lua") or os.environ.get("LUA") or "lua"
    return "probe.lua", {"main.lua": lines}, [[lua, "main.lua"]]


def program_php():
    lines = ["<?php", "declare(strict_types=1);", "require __DIR__ . '/probe.php';", "$o = new \\Brgen\\P();",
             "function t(object $o, int $i, string $prop, int|float $v): void {", "    $ok = $o->{'set_' . $prop}($v);", "    $g = $o->{$prop}();",
             "    echo 'CASE ', $i, ' ', $ok ? 'true' : 'false', ' ', $g === null ? 'none' : sprintf('%.17g', $g), \"\\n\";", "}"]
    for i, prop, v in calls():
        if prop == "t":
            lines.append(f"$o->t = {v};")
        else:
            lines.append(f"t($o, {i}, '{prop}', {lit(v)});")
    return "probe.php", {"main.php": lines}, [[shutil.which("php") or os.environ.get("PHP") or "php", "main.php"]]


def program_ts():
    lines = ["import * as m from './probe.ts';", "const o: any = { t: 0 };", "function t(i: number, prop: string, v: number) {",
             "    const ok = (m as any)[`P_set_${prop}`](o, v);", "    const g = (m as any)[`P_get_${prop}`](o);",
             "    console.log(`CASE ${i} ${ok} ${g === null || g === undefined ? 'none' : g}`);", "}"]
    for i, prop, v in calls():
        lines.append(f"o.t = {v};" if prop == "t" else f"t({i}, '{prop}', {lit(v)});")
    return "probe.ts", {"main.ts": lines, "package.json": ['{"type": "module"}']}, [["node", "--experimental-strip-types", "--no-warnings", "main.ts"]]


def program_zig(mode):
    lines = ['const std = @import("std");', 'const probe = @import("probe.zig");',
             "fn show(i: usize, ok: bool, g: anytype) void {",
             '    if (g) |v| { std.debug.print("CASE {d} {} {d}\\n", .{ i, ok, @as(f64, if (@TypeOf(v) == f64) v else @floatFromInt(v)) }); } else { std.debug.print("CASE {d} {} none\\n", .{ i, ok }); }', "}",
             "pub fn main() void {", "    var p = probe.P{};"]
    for i, prop, v in calls():
        if prop == "t":
            lines.append(f"    p.t = {v};")
        else:
            lines.append(f"    {{ const ok = p.set_{prop}({lit(v)}); show({i}, ok, p.{prop}()); }}")
    lines.append("}")
    return "probe.zig", {"main.zig": lines}, [["zig", "build-exe", "main.zig", "-O", mode, "--cache-dir", "zig-cache", "--global-cache-dir", "zig-cache"], ["./main"]]


PROGRAMS = {"c": program_c, "llvm": program_llvm, "go": program_go, "rust": program_rust, "python": program_python, "ruby": program_ruby,
            "lua": program_lua, "php": program_php, "ts": program_ts,
            "zig": lambda: program_zig("Debug"), "zig-fast": lambda: program_zig("ReleaseFast")}


def expected(lang):
    for i, step in enumerate(STEPS):
        if step[0] == "t":
            continue
        _, _, ok, value = step
        if value is NONE and lang in ZERO_ARMS:
            value = 0
        yield i, ok, value


def run(lang, work, ebm):
    dir = work / lang
    dir.mkdir()
    source, files, commands = PROGRAMS[lang]()
    generator = "zig" if lang.startswith("zig") else lang
    generated = sp.run([WORK_DIR / "tool" / f"ebm2{generator}", "-i", ebm], check=True, capture_output=True).stdout
    if "_append" in files:
        (dir / source).write_text(generated.decode() + "\n" + "\n".join(files.pop("_append")) + "\n")
    else:
        (dir / source).write_bytes(generated)
    for name, lines in files.items():
        (dir / name).write_text("\n".join(lines) + "\n")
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
            _, i, ok, value = line.split(" ", 3)
            if ok == "wrong-reason":  # Python: the ValueError of a refused value says why
                lines_ = got.setdefault("errors", [])
                lines_.append(f"{lang}: CASE {i}: ValueError {value}")
                continue
            got[int(i)] = (ok.lower() in ("1", "true"), None if value == "none" else float(value))
    lines = got.pop("errors", [])
    fails = len(lines)
    for i, ok, value in expected(lang):
        prop, v = STEPS[i][0], STEPS[i][1]
        g = got.get(i)
        passed = g is not None and g[0] == ok and (g[1] is None if value is None else g[1] is not None and math.isclose(g[1], value, rel_tol=1e-6))
        fails += not passed
        shown = "-" if g is None else f"{'ok' if g[0] else 'refused'} {('none' if g[1] is None else g[1])}"
        lines.append(f"{lang:8} set_{prop}({v}) t={'1' if i < 13 else '2'} want={'ok' if ok else 'refused'} {value} got={shown} {'PASS' if passed else 'FAIL'}")
    return lines, fails


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(PROGRAMS))
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--ebmgen", default=str(WORK_DIR / "tool" / "ebmgen"), help="the ebmgen to test (default: tool/ebmgen)")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="setter_arm_range_"))
    failed = []
    try:
        ebm = work / "probe.ebm"
        sp.run([args.ebmgen, "-i", HERE / "probe.bgn", "-o", ebm], check=True, capture_output=True)
        languages = args.languages.split(",")
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for lang, (lines, fails) in zip(languages, pool.map(lambda lang: run(lang, work, ebm), languages)):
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
