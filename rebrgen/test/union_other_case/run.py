#!/usr/bin/env python3
"""Encode of a union that holds another case than its condition chooses.

In probe.bgn, t chooses x (t = 1) or y (t = 2). A union holds the case that decode or a setter
wrote; when t is changed afterwards, encode must fail ("the union holds another case than its
condition chooses") and not write the field of the other case as 0.

unictest only decodes and encodes again, where the case always matches t, so it does not see this.

Cases (each from a new object):
  set   t = 1, set x = 5, encode: ok 0105
  moved t = 1, set x = 5, t = 2, encode: fails
  dec   decode 020007, encode: ok 020007
  dmove decode 020007, t = 1, encode: fails

Usage (from rebrgen/, after the tools are built into tool/):

    python test/union_other_case/run.py [-l go,llvm,ts,hike,rmw] [--keep] [--ebmgen PATH]

Without -l: go, llvm, ts and rmw. hike needs hikec (HIKEC, or HIKE_ROOT with hikec at its root).
The exit code is 1 when a case fails.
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

# (name, the encode succeeds, the encoded bytes)
CASES = [("set", True, "0105"), ("moved", False, None), ("dec", True, "020007"), ("dmove", False, None)]


def program_go(dir: pl.Path):
    lines = ['package main', '', 'import (', '\t"encoding/hex"', '\t"fmt"', ')', '',
             'func t(name string, p *P) {', '\tb, err := p.EncodeCopy(nil)',
             '\tif err != nil {', '\t\tfmt.Println("CASE", name, "fail", err)', '\t} else {', '\t\tfmt.Println("CASE", name, "ok", hex.EncodeToString(b))', '\t}', '}', '',
             'func dec() *P {', '\tp := &P{}', '\tif _, err := p.Decode([]byte{2, 0, 7}); err != nil {', '\t\tpanic(err)', '\t}', '\treturn p', '}', '',
             'func main() {',
             '\t{ p := &P{T: 1}; p.SetX(5); t("set", p) }',
             '\t{ p := &P{T: 1}; p.SetX(5); p.T = 2; t("moved", p) }',
             '\t{ p := dec(); t("dec", p) }',
             '\t{ p := dec(); p.T = 1; t("dmove", p) }',
             '}']
    (dir / "main.go").write_text("\n".join(lines) + "\n")
    (dir / "go.mod").write_text("module probe\n\ngo 1.24\n")
    return "probe.go", [["go", "build", "-o", "main", "."], ["./main"]]


def program_llvm(dir: pl.Path):
    # the struct is opaque to C; t is its first member
    lines = ['#include <stdio.h>', '#include <string.h>', '#include <stdbool.h>', '#include <stdint.h>', '#include <stddef.h>',
             'typedef struct { uint8_t* data; size_t limit; size_t offset; } Stream;',
             'int P_decode(void*, Stream*); int P_encode(void*, Stream*); bool P_set_x(void*, uint8_t);',
             'static void t(const char* name, unsigned char* p) {',
             '    uint8_t out[16]; Stream s = { out, sizeof out, 0 };',
             '    if (P_encode(p, &s) != 0) { printf("CASE %s fail\\n", name); return; }',
             '    printf("CASE %s ok ", name); for (size_t i = 0; i < s.offset; i++) printf("%02x", out[i]); printf("\\n");',
             '}',
             'static void dec(unsigned char* p) { uint8_t in[] = {2, 0, 7}; Stream s = { in, 3, 0 }; memset(p, 0, 256); if (P_decode(p, &s) != 0) printf("decode failed\\n"); }',
             'int main(void) {',
             '    _Alignas(16) unsigned char p[256];',
             '    memset(p, 0, sizeof p); p[0] = 1; P_set_x(p, 5); t("set", p);',
             '    memset(p, 0, sizeof p); p[0] = 1; P_set_x(p, 5); p[0] = 2; t("moved", p);',
             '    dec(p); t("dec", p);',
             '    dec(p); p[0] = 1; t("dmove", p);',
             '    return 0;', '}']
    (dir / "main.c").write_text("\n".join(lines) + "\n")
    return "probe.ll", [["clang", "-O0", "-w", "probe.ll", "main.c", "-o", "main"], ["./main"]]


def program_ts(dir: pl.Path):
    lines = ["import * as m from './probe.ts';",
             "const io = () => ({ view: new DataView(new ArrayBuffer(16)), offset: 0 });",
             "function t(name: string, o: any) {",
             "    const s = io();",
             "    try {", "        m.P_encode(s, o);",
             "        console.log(`CASE ${name} ok ${Buffer.from(s.view.buffer, 0, s.offset).toString('hex')}`);",
             "    } catch (e) {", "        console.log(`CASE ${name} fail ${e}`);", "    }", "}",
             "const dec = () => m.P_decode({ view: new DataView(new Uint8Array([2, 0, 7]).buffer), offset: 0 }) as any;",
             "{ const o: any = { t: 1 }; m.P_set_x(o, 5); t('set', o); }",
             "{ const o: any = { t: 1 }; m.P_set_x(o, 5); o.t = 2; t('moved', o); }",
             "{ const o = dec(); t('dec', o); }",
             "{ const o = dec(); o.t = 1; t('dmove', o); }"]
    (dir / "main.ts").write_text("\n".join(lines) + "\n")
    (dir / "package.json").write_text('{"type": "module"}\n')
    return "probe.ts", [["node", "--experimental-strip-types", "--no-warnings", "main.ts"]]


def hikec() -> str:
    if os.environ.get("HIKEC"):
        return os.environ["HIKEC"]
    root = os.environ.get("HIKE_ROOT")
    if root and (pl.Path(root) / "hikec").exists():
        return str(pl.Path(root) / "hikec")
    return shutil.which("hikec") or "hikec"


def program_hike(dir: pl.Path):
    # no printf in hike: each case writes a status byte (1 ok, 0 fail), a length and the bytes
    lines = ["package main", "",
             "func fopen(filename string, mode string) *byte", "func fclose(stream *byte) int",
             "func fwrite(ptr *byte, size int, nmemb int, stream *byte) int", "",
             "func t(fp *byte, p *PType) {",
             "\tvar enc ebmEncoder = ebmNewEncoder()",
             "\tvar head [2]byte",
             "\tif p.Encode(&enc) != 0 {",
             "\t\tfwrite(&head[0], 1, 2, fp)",
             "\t\treturn",
             "\t}",
             "\tb := ebmEncoderBytes(&enc)",
             "\thead[0] = 1",
             "\thead[1] = byte(len(b))",
             "\tfwrite(&head[0], 1, 2, fp)",
             "\tif len(b) > 0 {",
             "\t\tfwrite(&b[0], 1, len(b), fp)",
             "\t}",
             "}", "",
             "func dec(p *PType) {",
             "\tin := make([]byte, 3)",
             "\tin[0] = 2",
             "\tin[2] = 7",
             "\tvar d ebmDecoder = ebmNewDecoder(in)",
             "\tp.Decode(&d)",
             "}", "",
             "func main() int {",
             '\tfp := fopen("out.bin", "wb")',
             "\tvar a PType",
             "\ta.T = 1",
             "\ta.SetX(5)",
             "\tt(fp, &a)",
             "\tvar b PType",
             "\tb.T = 1",
             "\tb.SetX(5)",
             "\tb.T = 2",
             "\tt(fp, &b)",
             "\tvar c PType",
             "\tdec(&c)",
             "\tt(fp, &c)",
             "\tvar d PType",
             "\tdec(&d)",
             "\td.T = 1",
             "\tt(fp, &d)",
             "\tfclose(fp)",
             "\treturn 0",
             "}"]
    (dir / "main.hike").write_text("\n".join(lines) + "\n")
    return "generated.hike", [[hikec(), "build", "-o", "main", "generated.hike", "main.hike"], ["./main"]]


PROGRAMS = {"go": program_go, "llvm": program_llvm, "ts": program_ts, "hike": program_hike}


def hike_output(dir: pl.Path) -> str:
    data = (dir / "out.bin").read_bytes()
    lines, at = [], 0
    for name, _, _ in CASES:
        if at + 2 > len(data):
            break
        ok, n = data[at], data[at + 1]
        at += 2
        lines.append(f"CASE {name} ok {data[at:at + n].hex()}" if ok else f"CASE {name} fail")
        at += n
    return "\n".join(lines)


def rmw_output(dir: pl.Path, ebm: pl.Path) -> str:
    """ebm2rmw runs the format itself: --modify-fields changes the object after the decode."""
    decoded = dir / "in.bin"
    decoded.write_bytes(bytes.fromhex("020007"))
    union = re.search(r"self<P>\.(\w+)\[0\]", rmw(ebm, "--dump-ops").stdout).group(1)
    steps = {"set": [f"--modify-fields=t=1;{union}[0].x=5"], "moved": [f"--modify-fields=t=1;{union}[0].x=5;t=2"],
             "dec": ["--binary-file", decoded], "dmove": ["--binary-file", decoded, "--modify-fields=t=1"]}
    lines = []
    for name, arguments in steps.items():
        r = rmw(ebm, *arguments, "--dump-output")
        found = re.search(r"Encoded output \(hex\): (\w+)", r.stdout + r.stderr)
        if r.returncode == 0 and found:
            lines.append(f"CASE {name} ok {found.group(1)}")
        elif "the union holds another case than its condition chooses" in r.stderr:
            lines.append(f"CASE {name} fail")
        else:
            lines.append(f"CASE {name} error {r.stderr[-300:]}")
    return "\n".join(lines)


def rmw(ebm: pl.Path, *arguments):
    return sp.run([WORK_DIR / "tool" / "ebm2rmw", "-i", ebm, "--entry-point", "P", *arguments], capture_output=True, text=True)


def run(lang: str, work: pl.Path, ebm: pl.Path):
    dir = work / lang
    dir.mkdir()
    out, commands = "", []
    if lang == "rmw":
        out = rmw_output(dir, ebm)
    else:
        source, commands = PROGRAMS[lang](dir)
        generated = sp.run([WORK_DIR / "tool" / f"ebm2{lang}", "-i", ebm], check=True, capture_output=True).stdout
        (dir / source).write_bytes(generated)
    for command in commands:
        r = sp.run(command, cwd=dir, capture_output=True, text=True, env={**os.environ, "GOCACHE": str(dir / "gocache"), "GOFLAGS": "-mod=mod"})
        if r.returncode != 0:
            return [f"== {lang}: {' '.join(map(str, command))} failed (exit {r.returncode})\n{r.stdout[-3000:]}{r.stderr[-3000:]}"], 1
        out = r.stdout
    if lang == "hike":
        out = hike_output(dir)
    got = {}
    for line in out.splitlines():
        if line.startswith("CASE "):
            parts = line.split(" ")
            got[parts[1]] = (parts[2] == "ok", parts[3] if parts[2] == "ok" and len(parts) > 3 else None, line)
    lines, fails = [], 0
    for name, ok, hex_ in CASES:
        g = got.get(name)
        passed = g is not None and g[0] == ok and (not ok or g[1] == hex_) and not g[2].startswith(f"CASE {name} error")
        fails += not passed
        want = f"ok {hex_}" if ok else "fail"
        lines.append(f"{lang:5} {name:6} want={want:10} got={g[2][5:] if g else '-'} {'PASS' if passed else 'FAIL'}")
    return lines, fails


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default="go,llvm,ts,rmw")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    parser.add_argument("--ebmgen", default=str(WORK_DIR / "tool" / "ebmgen"), help="the ebmgen to test (default: tool/ebmgen)")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="union_other_case_"))
    fails = 0
    try:
        ebm = work / "probe.ebm"
        sp.run([args.ebmgen, "-i", HERE / "probe.bgn", "-o", ebm], check=True, capture_output=True)
        for lang in args.languages.split(","):
            lines, n = run(lang, work, ebm)
            fails += n
            print("\n".join(lines))
    finally:
        if args.keep:
            print(f"kept: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    print("OK" if fails == 0 else f"FAIL ({fails})")
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
