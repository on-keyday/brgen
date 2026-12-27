#!/usr/bin/env python3
"""Checks the length of a subrange when it is written.

`x :T(input = input.subrange(n))` with an object where T writes more or fewer bytes than n:
the encode must fail. If it goes on, the bytes and the length field do not agree, and a
language that reserves the subrange first gives out what the buffer had before.

unictest encodes only what it decoded, where the length is right. This makes an object with
all fields 0, sets one length to a value from CASES and encodes. It uses the drivers of
test/encode_range, and has its own for Go (each way of writing), Rust, Zig and LLVM.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/subrange_length/run.py [-l python,ruby,...,go-std-io,go-slice-io,go-append-io,rust,rust-zero-copy,zig,llvm] [--keep] [--ebmgen PATH]
"""

import pathlib as pl
import sys

HERE = pl.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "encode_range"))
import run as encode_range  # noqa: E402

# (format, field, index, value, the encode succeeds)
CASES = [
    (fmt, field, None, value, value == right)
    for fmt, field, right, values in (
        ("One", "n", 2, (0, 1, 2, 3, 40)),
        ("Outer", "n", 3, (0, 2, 3, 4)),
        ("Nested", "m.n", 2, (0, 1, 2, 3)),
        ("Items", "n", 0, (0, 1, 2)),
    )
    for value in values
]

# TypeScript has no constructor for a format: it decodes these bytes
VALID = {"One": [2], "Outer": [3], "Nested": [2], "Items": [0]}


def run_ts(bigint: bool):
    def run(dir: pl.Path, ebm: pl.Path) -> list:
        commands = encode_range.run_ts(dir, ebm, bigint)
        main = dir / "main.ts"
        text = main.read_text()
        old = "(m as any)[fmt + '_decode'](io());"
        assert old in text
        new = "(m as any)[fmt + '_decode'](((v: any) => { new Uint8Array(v.view.buffer).set((%s as any)[fmt]); return v; })(io()));" % VALID
        main.write_text(text.replace(old, new))
        return commands

    return run


GO_ENCODE = {
    "std-io": "var b bytes.Buffer; err := o.Write(&b); return b.Bytes(), err",
    "slice-io": "return o.Encode(make([]byte, 64))",
    "append-io": "return o.Append(nil)",
}


def run_go(io: str):
    lang = f"go-{io}"

    def run(dir: pl.Path, ebm: pl.Path) -> list:
        (dir / "probe.go").write_bytes(encode_range.generate("go", ebm, ["--package=main"]))
        (dir / "go.mod").write_text("module probe\n\ngo 1.21\n")
        lines = ["package main", "", 'import (', '\t"fmt"', *(['\t"bytes"'] if io == "std-io" else []), ")", "",
                 "func t(name string, encode func() ([]byte, error)) {", "\tb, err := encode()",
                 '\tif err != nil {', '\t\tfmt.Printf("CASE %s fail %v\\n", name, err)', "\t\treturn", "\t}",
                 '\tfmt.Printf("CASE %s ok %x\\n", name, b)', "}", "", "func main() {"]
        for name, fmt, field, _, value, _ in encode_range.cases(lang):
            target = ".".join(part.capitalize() for part in field.split("."))
            lines.append(f'\tt("{name}", func() ([]byte, error) {{ o := &{fmt}{{}}; o.{target} = {value}; {GO_ENCODE[io]} }})')
        (dir / "main.go").write_text("\n".join(lines + ["}"]) + "\n")
        return [["go", "build", "-o", dir / "probe", "."], [dir / "probe"]]

    return run


def run_rust(lang: str, flags: list):
    def run(dir: pl.Path, ebm: pl.Path) -> list:
        (dir / "probe.rs").write_bytes(encode_range.generate("rust", ebm, flags))
        lines = ["#![allow(warnings)]", "mod probe;", "use std::io::Cursor;", "fn main() {"]
        for name, fmt, field, _, value, _ in encode_range.cases(lang):
            lines.append(f"    {{ let mut o = probe::{fmt}::default(); o.{field} = {value}; let mut b: Vec<u8> = Vec::new(); "
                         f'match o.encode(&mut Cursor::new(&mut b)) {{ Ok(_) => println!("CASE {name} ok {{:02x?}}", b), Err(e) => println!("CASE {name} fail {{:?}}", e) }} }}')
        (dir / "main.rs").write_text("\n".join(lines + ["}"]) + "\n")
        return [["rustc", "--edition", "2021", "-A", "warnings", dir / "main.rs", "-o", dir / "main"], [dir / "main"]]

    return run


def run_zig(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.zig").write_bytes(encode_range.generate("zig", ebm))
    # a name of a case has no brace
    lines = ['const std = @import("std");', 'const probe = @import("probe.zig");', "pub fn main() !void {",
             "    const allocator = std.heap.page_allocator;"]
    for name, fmt, field, _, value, _ in encode_range.cases("zig"):
        lines.append(f"    {{ var o: probe.{fmt} = .{{}}; o.{field} = {value}; var b: std.ArrayList(u8) = .{{}}; "
                     f'if (o.encode(b.writer(allocator))) |_| {{ std.debug.print("CASE {name} ok {{any}}\\n", .{{b.items}}); }} '
                     f'else |e| {{ std.debug.print("CASE {name} fail {{}}\\n", .{{e}}); }} }}')
    (dir / "main.zig").write_text("\n".join(lines + ["}"]) + "\n")
    # std.debug.print writes to stderr
    return [["zig", "build-exe", "main.zig", "-femit-bin=main"], ["sh", "-c", "./main 2>&1"]]


def run_llvm(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.ll").write_bytes(encode_range.generate("llvm", ebm))
    formats = sorted({fmt for fmt, *_ in CASES})
    lines = ["#include <stdint.h>", "#include <stdio.h>", "#include <string.h>",
             "typedef struct { uint8_t* data; size_t limit; size_t offset; } Stream;",
             *(f"int {fmt}_encode(void* self, Stream* out);" for fmt in formats), "int main(void) {"]
    for name, fmt, _, _, value, _ in encode_range.cases("llvm"):
        # the size of the struct is not known here; the length is its first byte
        lines.append(f"    {{ _Alignas(16) static uint8_t self[4096]; uint8_t b[64]; memset(b, 0xEE, sizeof b); self[0] = {value}; Stream s = {{b, sizeof b, 0}}; "
                     f'if ({fmt}_encode(self, &s) != 0) {{ puts("CASE {name} fail"); }} '
                     f'else {{ printf("CASE {name} ok "); for (size_t i = 0; i < s.offset; i++) {{ printf("%02x", b[i]); }} puts(""); }} }}')
    (dir / "main.c").write_text("\n".join(lines + ["    return 0;", "}"]) + "\n")
    return [["clang", "-w", dir / "main.c", dir / "probe.ll", "-o", dir / "main"], [dir / "main"]]


def main() -> int:
    encode_range.HERE = HERE
    encode_range.__doc__ = __doc__
    encode_range.CASES = CASES
    # both lengths are held as the u8 field `c` of test/encode_range is
    for lang, storage in encode_range.STORAGE.items():
        encode_range.STORAGE[lang] = {field: storage["c"] for field in ("n", "m.n")} if "c" in storage else {}
    encode_range.RUNNERS |= {"ts": run_ts(False), "ts-bigint": run_ts(True),
                             **{f"go-{io}": run_go(io) for io in GO_ENCODE},
                             "rust": run_rust("rust", []), "rust-zero-copy": run_rust("rust-zero-copy", ["--zero-copy"]),
                             "zig": run_zig, "llvm": run_llvm}
    for lang in encode_range.RUNNERS:
        encode_range.STORAGE.setdefault(lang, {})
    encode_range.LANGUAGES = list(encode_range.RUNNERS)
    return encode_range.main()


if __name__ == "__main__":
    sys.exit(main())
