#!/usr/bin/env python3
"""Checks what an encode of `x :T(input = data)` does to data and its length (ADR 0070).

unictest encodes only what it decoded, where data, n and x agree. This makes objects by hand:

  overwrite   data and n hold other values than x makes: the encode writes the bytes of x, and
              data and n are those after it
  twice       the same object encoded again: the same bytes
  fail        x is longer than n can hold: the encode fails and data and n are as they were
  fixed       data of a fixed size, which x fills
  fixed_fail  data of a fixed size, which x does not fill: the encode fails, data is as it was
  expr_ok     a length the encode does not set ([n * 2]u8), which x fits
  expr_fail   a length the encode does not set, which x does not fit: fails, data is as it was

c, llvm and rmw also run nested (N: x of P read from bytes inside x) and window (W: P in a subrange).
rmw makes the objects with --modify-fields, encodes them with --encode-count and reads them with --print-fields.
elixir values do not change: n and data after an encode are those read from the bytes again.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/input_from_bytes/run.py [-l python,go-std-io,go-slice-io,go-append-io,cpp,rust,rust-zero-copy,ts,c,c-grow,c-emit,llvm,rmw,elixir] [--keep]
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

EXPECTED = [
    "CASE overwrite 0301020307 3 010203",
    "CASE twice 0301020307 3 010203",
    "CASE fail error 2 aabb",
    "CASE fixed 1234 1234",
    "CASE fixed_fail error 010203",
    "CASE expr_ok 011234 1 1234",
    "CASE expr_fail error 2 01020304",
]


def generate(lang: str, ebm: pl.Path, flags: list = []) -> bytes:
    return sp.run([WORK_DIR / "tool" / f"ebm2{lang}", "-i", ebm, *flags], check=True, capture_output=True).stdout


def run_python(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.py").write_bytes(generate("python", ebm))
    (dir / "main.py").write_text("""import io
import probe

def enc(o):
    b = io.BytesIO()
    try:
        o.encode(b)
        return b.getvalue().hex()
    except Exception:
        return "error"

def make_p(n, data, r, tail):
    o = probe.P()
    o.n, o.data, o.tail = n, bytearray(data), tail
    o.x = probe.Rest()
    o.x.r = bytearray(r)
    return o

o = make_p(5, [9] * 5, [1, 2, 3], 7)
s = enc(o); print("CASE overwrite", s, o.n, bytes(o.data).hex())
s = enc(o); print("CASE twice", s, o.n, bytes(o.data).hex())
o = make_p(2, [0xaa, 0xbb], [1] * 300, 0)
s = enc(o); print("CASE fail", s, o.n, bytes(o.data).hex())
o = probe.F(); o.data = bytearray([0, 0]); o.x = 0x1234
s = enc(o); print("CASE fixed", s, bytes(o.data).hex())
o = probe.G(); o.data = bytearray([1, 2, 3]); o.x = 5
s = enc(o); print("CASE fixed_fail", s, bytes(o.data).hex())
o = probe.E(); o.n = 1; o.data = bytearray([9, 9]); o.x = 0x1234
s = enc(o); print("CASE expr_ok", s, o.n, bytes(o.data).hex())
o = probe.E(); o.n = 2; o.data = bytearray([1, 2, 3, 4]); o.x = 5
s = enc(o); print("CASE expr_fail", s, o.n, bytes(o.data).hex())
""")
    return [[sys.executable, dir / "main.py"]]


GO_ENCODE = {
    "std-io": "var b bytes.Buffer; err := o.Write(&b); return b.Bytes(), err",
    "slice-io": "return o.Encode(make([]byte, 1024))",
    "append-io": "return o.Append(nil)",
}


def run_go(io: str):
    def run(dir: pl.Path, ebm: pl.Path) -> list:
        (dir / "probe.go").write_bytes(generate("go", ebm, ["--package=main"]))
        (dir / "go.mod").write_text("module probe\n\ngo 1.21\n")
        e = GO_ENCODE[io]
        (dir / "main.go").write_text(f"""package main

import (
\t"bytes"
\t"encoding/hex"
\t"fmt"
)

var _ = bytes.Repeat

func enc(b []byte, err error) string {{
\tif err != nil {{
\t\treturn "error"
\t}}
\treturn hex.EncodeToString(b)
}}

func main() {{
\th := hex.EncodeToString
\t{{
\t\to := &P{{N: 5, Data: []byte{{9, 9, 9, 9, 9}}, X: Rest{{R: []byte{{1, 2, 3}}}}, Tail: 7}}
\t\ts := enc(func() ([]byte, error) {{ {e} }}())
\t\tfmt.Println("CASE overwrite", s, o.N, h(o.Data))
\t\ts = enc(func() ([]byte, error) {{ {e} }}())
\t\tfmt.Println("CASE twice", s, o.N, h(o.Data))
\t}}
\t{{
\t\to := &P{{N: 2, Data: []byte{{0xaa, 0xbb}}, X: Rest{{R: bytes.Repeat([]byte{{1}}, 300)}}}}
\t\ts := enc(func() ([]byte, error) {{ {e} }}())
\t\tfmt.Println("CASE fail", s, o.N, h(o.Data))
\t}}
\t{{
\t\to := &F{{X: 0x1234}}
\t\ts := enc(func() ([]byte, error) {{ {e} }}())
\t\tfmt.Println("CASE fixed", s, h(o.Data[:]))
\t}}
\t{{
\t\to := &G{{Data: [3]byte{{1, 2, 3}}, X: 5}}
\t\ts := enc(func() ([]byte, error) {{ {e} }}())
\t\tfmt.Println("CASE fixed_fail", s, h(o.Data[:]))
\t}}
\t{{
\t\to := &E{{N: 1, Data: []byte{{9, 9}}, X: 0x1234}}
\t\ts := enc(func() ([]byte, error) {{ {e} }}())
\t\tfmt.Println("CASE expr_ok", s, o.N, h(o.Data))
\t}}
\t{{
\t\to := &E{{N: 2, Data: []byte{{1, 2, 3, 4}}, X: 5}}
\t\ts := enc(func() ([]byte, error) {{ {e} }}())
\t\tfmt.Println("CASE expr_fail", s, o.N, h(o.Data))
\t}}
}}
""")
        return [["go", "build", "-o", dir / "probe", "."], [dir / "probe"]]

    return run


def futils_include() -> str:
    futils = os.environ.get("FUTILS_DIR", "/opt/futils")
    for candidate in (pl.Path(futils) / "src" / "include", pl.Path(futils) / "include"):
        if candidate.is_dir():
            return str(candidate)
    return futils


def run_cpp(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.hpp").write_bytes(generate("cpp", ebm))
    (dir / "main.cpp").write_text("""#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include "probe.hpp"

template <class V>
std::string hx(const V& v) {
    std::string s;
    char b[3];
    for (auto c : v) {
        std::snprintf(b, sizeof b, "%02x", unsigned(std::uint8_t(c)));
        s += b;
    }
    return s;
}

template <class T>
std::string enc(T& o) {
    std::array<std::uint8_t, 1024> buf{};
    ::futils::binary::writer w{::futils::view::wvec(buf.data(), buf.size())};
    if (o.encode(w)) {
        return "error";
    }
    return hx(std::vector<std::uint8_t>(buf.data(), buf.data() + w.offset()));
}

int main() {
    {
        P o{};
        o.n = 5, o.data = {9, 9, 9, 9, 9}, o.x.r = {1, 2, 3}, o.tail = 7;
        auto s = enc(o);
        std::printf("CASE overwrite %s %d %s\\n", s.c_str(), int(o.n), hx(o.data).c_str());
        s = enc(o);
        std::printf("CASE twice %s %d %s\\n", s.c_str(), int(o.n), hx(o.data).c_str());
    }
    {
        P o{};
        o.n = 2, o.data = {0xaa, 0xbb}, o.x.r = std::vector<std::uint8_t>(300, 1);
        auto s = enc(o);
        std::printf("CASE fail %s %d %s\\n", s.c_str(), int(o.n), hx(o.data).c_str());
    }
    {
        F o{};
        o.x = 0x1234;
        auto s = enc(o);
        std::printf("CASE fixed %s %s\\n", s.c_str(), hx(o.data).c_str());
    }
    {
        G o{};
        o.data = {1, 2, 3}, o.x = 5;
        auto s = enc(o);
        std::printf("CASE fixed_fail %s %s\\n", s.c_str(), hx(o.data).c_str());
    }
    {
        E o{};
        o.n = 1, o.data = {9, 9}, o.x = 0x1234;
        auto s = enc(o);
        std::printf("CASE expr_ok %s %d %s\\n", s.c_str(), int(o.n), hx(o.data).c_str());
    }
    {
        E o{};
        o.n = 2, o.data = {1, 2, 3, 4}, o.x = 5;
        auto s = enc(o);
        std::printf("CASE expr_fail %s %d %s\\n", s.c_str(), int(o.n), hx(o.data).c_str());
    }
    return 0;
}
""")
    return [["clang++", "-std=c++20", "-w", "-I", futils_include(), dir / "main.cpp", "-o", dir / "main"], [dir / "main"]]


def run_rust(flags: list):
    def run(dir: pl.Path, ebm: pl.Path) -> list:
        (dir / "probe.rs").write_bytes(generate("rust", ebm, flags))
        (dir / "main.rs").write_text("""#![allow(warnings)]
mod probe;

fn hx(b: &[u8]) -> String {
    b.iter().map(|x| format!("{:02x}", x)).collect()
}

macro_rules! enc {
    ($o:expr) => {{
        let mut b: Vec<u8> = Vec::new();
        match $o.encode(&mut std::io::Cursor::new(&mut b)) {
            Ok(_) => hx(&b),
            Err(_) => "error".to_string(),
        }
    }};
}

fn main() {
    {
        let mut o = probe::P::default();
        o.n = 5;
        o.data = vec![9u8; 5].into();
        o.x.r = vec![1u8, 2, 3].into();
        o.tail = 7;
        let s = enc!(o);
        println!("CASE overwrite {} {} {}", s, o.n, hx(&o.data));
        let s = enc!(o);
        println!("CASE twice {} {} {}", s, o.n, hx(&o.data));
    }
    {
        let mut o = probe::P::default();
        o.n = 2;
        o.data = vec![0xaau8, 0xbb].into();
        o.x.r = vec![1u8; 300].into();
        let s = enc!(o);
        println!("CASE fail {} {} {}", s, o.n, hx(&o.data));
    }
    {
        let mut o = probe::F::default();
        o.x = 0x1234;
        let s = enc!(o);
        println!("CASE fixed {} {}", s, hx(&o.data));
    }
    {
        let mut o = probe::G::default();
        o.data = [1, 2, 3];
        o.x = 5;
        let s = enc!(o);
        println!("CASE fixed_fail {} {}", s, hx(&o.data));
    }
    {
        let mut o = probe::E::default();
        o.n = 1;
        o.data = vec![9u8, 9].into();
        o.x = 0x1234;
        let s = enc!(o);
        println!("CASE expr_ok {} {} {}", s, o.n, hx(&o.data));
    }
    {
        let mut o = probe::E::default();
        o.n = 2;
        o.data = vec![1u8, 2, 3, 4].into();
        o.x = 5;
        let s = enc!(o);
        println!("CASE expr_fail {} {} {}", s, o.n, hx(&o.data));
    }
}
""")
        return [["rustc", "--edition", "2021", "-A", "warnings", dir / "main.rs", "-o", dir / "main"], [dir / "main"]]

    return run


def run_ts(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.ts").write_bytes(generate("ts", ebm))
    (dir / "package.json").write_text('{"type": "module"}\n')
    (dir / "main.ts").write_text("""import * as m from './probe.ts';

const hx = (b: Uint8Array) => Array.from(b).map((x) => x.toString(16).padStart(2, '0')).join('');

function enc(fmt: string, o: any): string {
    const w = { view: new DataView(new ArrayBuffer(1024)), offset: 0 };
    try {
        (m as any)[fmt + '_encode'](w, o);
        return hx(new Uint8Array(w.view.buffer, 0, w.offset));
    } catch (e) {
        return 'error';
    }
}

let o: any = { n: 5, data: new Uint8Array([9, 9, 9, 9, 9]), x: { r: new Uint8Array([1, 2, 3]) }, tail: 7 };
let s = enc('P', o);
console.log(`CASE overwrite ${s} ${o.n} ${hx(o.data)}`);
s = enc('P', o);
console.log(`CASE twice ${s} ${o.n} ${hx(o.data)}`);
o = { n: 2, data: new Uint8Array([0xaa, 0xbb]), x: { r: new Uint8Array(300).fill(1) }, tail: 0 };
s = enc('P', o);
console.log(`CASE fail ${s} ${o.n} ${hx(o.data)}`);
o = { data: new Uint8Array([0, 0]), x: 0x1234 };
s = enc('F', o);
console.log(`CASE fixed ${s} ${hx(o.data)}`);
o = { data: new Uint8Array([1, 2, 3]), x: 5 };
s = enc('G', o);
console.log(`CASE fixed_fail ${s} ${hx(o.data)}`);
o = { n: 1, data: new Uint8Array([9, 9]), x: 0x1234 };
s = enc('E', o);
console.log(`CASE expr_ok ${s} ${o.n} ${hx(o.data)}`);
o = { n: 2, data: new Uint8Array([1, 2, 3, 4]), x: 5 };
s = enc('E', o);
console.log(`CASE expr_fail ${s} ${o.n} ${hx(o.data)}`);
""")
    return [["node", dir / "main.ts"]]


# C: the output is a buffer of 1024 bytes (c), an empty one that grow makes larger by only what it
# is asked for, always at another address (c-grow, with EBM_C_ENCODER_GROW), or a buffer that emit
# copies the bytes into (c-emit). ASan and LeakSanitizer: what reserve made is freed, and only that.
C_MAIN = r"""#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "probe.h"

typedef struct { void* data; size_t size; size_t capacity; } Vec;
static void* made[64];
static int made_count = 0;
static int reserve(EncoderInput* self, VECTOR_OF(void)* v, size_t size, size_t elem_size) {
    Vec* vec = (Vec*)v;
    (void)self;
    if (vec->capacity >= size) return 0;
    void* data = malloc(size * elem_size);
    if (!data) return -1;
    if (vec->size) memcpy(data, vec->data, vec->size * elem_size);
    made[made_count++] = data;
    vec->data = data;
    vec->capacity = size;
    return 0;
}
/* frees only what reserve made: the bytes set below are on the stack */
static void release(FreeFunctionInput* self, VECTOR_OF(void)* v, size_t elem_size) {
    Vec* vec = (Vec*)v;
    (void)self, (void)elem_size;
    for (int i = 0; i < made_count; i++) {
        if (made[i] && made[i] == vec->data) {
            free(made[i]);
            made[i] = NULL;
            return;
        }
    }
}
static int grow(EncoderInput* self, size_t size) {
    size_t capacity = self->offset + size;
    uint8_t* data = (uint8_t*)malloc(capacity ? capacity : 1);
    if (!data) return -1;
    if (self->data_end != self->data) memcpy(data, self->data, (size_t)(self->data_end - self->data)); /* all of it: bits may be written after offset */
    free(self->data);
    self->data = data;
    self->data_end = data + capacity;
    return 0;
}
static int emit(EncoderInput* self, const VECTOR_OF(uint8_t)* data, size_t size) {
    if (size > (size_t)(self->data_end - self->data) - self->offset || data->size != size) return -1;
    memcpy(self->data + self->offset, data->data, size);
    self->offset += size;
    return 0;
}
static FreeFunctionInput free_input;
static uint8_t buffer[1024];
static char out[4096];
static const char* hex(const uint8_t* p, size_t n) {
    static char s[4][2100];
    static int k = 0;
    char* r = s[k++ % 4];
    r[0] = 0;
    for (size_t i = 0; i < n; i++) sprintf(r + 2 * i, "%02x", p[i]);
    return r;
}
#define ENC(F, o) enc((int (*)(void*, EncoderInput*))F##_encode, (o))
static const char* enc(int (*encode)(void*, EncoderInput*), void* o) {
    EncoderInput e;
    memset(&e, 0, sizeof e);
    e.reserve = reserve;
    e.free_input = &free_input;
    if (MODE == 1) {
        e.grow = grow;
    } else {
        e.data = buffer;
        e.data_end = buffer + sizeof buffer;
        if (MODE == 2) e.emit = emit;
    }
    int r = encode(o, &e);
    snprintf(out, sizeof out, "%s", r ? "error" : hex(e.data, e.offset));
    if (MODE == 1) free(e.data);
    return out;
}
#define VEC(v, a) ((v).data = (a), (v).size = (v).capacity = sizeof(a))
int main(void) {
    free_input.free = release;
    {
        P o;
        uint8_t data[] = {9, 9, 9, 9, 9}, r[] = {1, 2, 3};
        memset(&o, 0, sizeof o);
        o.n = 5, VEC(o.data, data), VEC(o.x.r, r), o.tail = 7;
        const char* s = ENC(P, &o);
        printf("CASE overwrite %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
        s = ENC(P, &o);
        printf("CASE twice %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
        release(&free_input, (VECTOR_OF(void)*)(void*)&o.data, 1);
    }
    {
        P o;
        uint8_t data[] = {0xaa, 0xbb}, r[300];
        memset(&o, 0, sizeof o);
        memset(r, 1, sizeof r);
        o.n = 2, VEC(o.data, data), VEC(o.x.r, r);
        const char* s = ENC(P, &o);
        printf("CASE fail %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
    }
    {
        F o;
        memset(&o, 0, sizeof o);
        o.x = 0x1234;
        const char* s = ENC(F, &o);
        printf("CASE fixed %s %s\n", s, hex(o.data, sizeof o.data));
    }
    {
        G o;
        memset(&o, 0, sizeof o);
        o.data[0] = 1, o.data[1] = 2, o.data[2] = 3, o.x = 5;
        const char* s = ENC(G, &o);
        printf("CASE fixed_fail %s %s\n", s, hex(o.data, sizeof o.data));
    }
    {
        E o;
        uint8_t data[] = {9, 9};
        memset(&o, 0, sizeof o);
        o.n = 1, VEC(o.data, data), o.x = 0x1234;
        const char* s = ENC(E, &o);
        printf("CASE expr_ok %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
        release(&free_input, (VECTOR_OF(void)*)(void*)&o.data, 1);
    }
    {
        E o;
        uint8_t data[] = {1, 2, 3, 4};
        memset(&o, 0, sizeof o);
        o.n = 2, VEC(o.data, data), o.x = 5;
        const char* s = ENC(E, &o);
        printf("CASE expr_fail %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
    }
    {
        N o;
        uint8_t outer[] = {8}, data[] = {9}, r[] = {1, 2, 3};
        memset(&o, 0, sizeof o);
        o.m = 1, VEC(o.outer, outer), o.x.n = 1, VEC(o.x.data, data), VEC(o.x.x.r, r), o.x.tail = 7;
        const char* s = ENC(N, &o);
        printf("CASE nested %s %d %s %d %s\n", s, o.m, hex(o.outer.data, o.outer.size), o.x.n, hex(o.x.data.data, o.x.data.size));
        release(&free_input, (VECTOR_OF(void)*)(void*)&o.outer, 1);
        release(&free_input, (VECTOR_OF(void)*)(void*)&o.x.data, 1);
    }
    {
        W o;
        uint8_t data[] = {9}, r[] = {1, 2, 3};
        memset(&o, 0, sizeof o);
        o.len = 5, o.w.n = 1, VEC(o.w.data, data), VEC(o.w.x.r, r), o.w.tail = 7;
        const char* s = ENC(W, &o);
        printf("CASE window %s %d %s\n", s, o.w.n, hex(o.w.data.data, o.w.data.size));
        release(&free_input, (VECTOR_OF(void)*)(void*)&o.w.data, 1);
    }
    return 0;
}
"""

C_MORE = [
    "CASE nested 050301020307 5 0301020307 3 010203",
    "CASE window 050301020307 3 010203",
]


def run_c(mode: int):
    def run(dir: pl.Path, ebm: pl.Path) -> list:
        (dir / "probe.h").write_bytes(generate("c", ebm))
        (dir / "main.c").write_text(C_MAIN)
        return [["clang", "-g", "-fsanitize=address", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-parameter",
                 f"-DMODE={mode}", *(["-DEBM_C_ENCODER_GROW"] if mode == 1 else []), dir / "main.c", "-o", dir / "main"], [dir / "main"]]

    return run


LLVM_MAIN = r"""#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* the types of probe.ll: %Vec, %Stream and the formats */
typedef struct { uint8_t* data; uint64_t size; uint64_t capacity; } Vec;
typedef struct { uint8_t* data; uint64_t limit; uint64_t offset; } Stream;
typedef struct { Vec r; } Rest;
typedef struct { uint8_t n; Vec data; Rest x; uint8_t tail; } P;
typedef struct { uint8_t data[2]; uint16_t x; } F;
typedef struct { uint8_t data[3]; uint16_t x; } G;
typedef struct { uint8_t n; Vec data; uint16_t x; } E;
typedef struct { uint8_t m; Vec outer; P x; } N;
typedef struct { uint8_t len; P w; } W;
int P_encode(P*, Stream*);
int F_encode(F*, Stream*);
int G_encode(G*, Stream*);
int E_encode(E*, Stream*);
int N_encode(N*, Stream*);
int W_encode(W*, Stream*);

static uint8_t buffer[1024];
static char out[4096];
static const char* hex(const uint8_t* p, size_t n) {
    static char s[4][2100];
    static int k = 0;
    char* r = s[k++ % 4];
    r[0] = 0;
    for (size_t i = 0; i < n; i++) sprintf(r + 2 * i, "%02x", p[i]);
    return r;
}
#define ENC(F, o) enc((int (*)(void*, Stream*))F##_encode, (o))
static const char* enc(int (*encode)(void*, Stream*), void* o) {
    Stream s = {buffer, sizeof buffer, 0};
    int r = encode(o, &s);
    snprintf(out, sizeof out, "%s", r ? "error" : hex(s.data, s.offset));
    return out;
}
/* llvm frees no vector: the bytes set here stay on the stack */
#define VEC(v, a) ((v).data = (a), (v).size = (v).capacity = sizeof(a))
int main(void) {
    {
        P o;
        uint8_t data[] = {9, 9, 9, 9, 9}, r[] = {1, 2, 3};
        memset(&o, 0, sizeof o);
        o.n = 5, VEC(o.data, data), VEC(o.x.r, r), o.tail = 7;
        const char* s = ENC(P, &o);
        printf("CASE overwrite %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
        s = ENC(P, &o);
        printf("CASE twice %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
    }
    {
        P o;
        uint8_t data[] = {0xaa, 0xbb}, r[300];
        memset(&o, 0, sizeof o);
        memset(r, 1, sizeof r);
        o.n = 2, VEC(o.data, data), VEC(o.x.r, r);
        const char* s = ENC(P, &o);
        printf("CASE fail %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
    }
    {
        F o;
        memset(&o, 0, sizeof o);
        o.x = 0x1234;
        const char* s = ENC(F, &o);
        printf("CASE fixed %s %s\n", s, hex(o.data, sizeof o.data));
    }
    {
        G o;
        memset(&o, 0, sizeof o);
        o.data[0] = 1, o.data[1] = 2, o.data[2] = 3, o.x = 5;
        const char* s = ENC(G, &o);
        printf("CASE fixed_fail %s %s\n", s, hex(o.data, sizeof o.data));
    }
    {
        E o;
        uint8_t data[] = {9, 9};
        memset(&o, 0, sizeof o);
        o.n = 1, VEC(o.data, data), o.x = 0x1234;
        const char* s = ENC(E, &o);
        printf("CASE expr_ok %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
    }
    {
        E o;
        uint8_t data[] = {1, 2, 3, 4};
        memset(&o, 0, sizeof o);
        o.n = 2, VEC(o.data, data), o.x = 5;
        const char* s = ENC(E, &o);
        printf("CASE expr_fail %s %d %s\n", s, o.n, hex(o.data.data, o.data.size));
    }
    {
        N o;
        uint8_t outer[] = {8}, data[] = {9}, r[] = {1, 2, 3};
        memset(&o, 0, sizeof o);
        o.m = 1, VEC(o.outer, outer), o.x.n = 1, VEC(o.x.data, data), VEC(o.x.x.r, r), o.x.tail = 7;
        const char* s = ENC(N, &o);
        printf("CASE nested %s %d %s %d %s\n", s, o.m, hex(o.outer.data, o.outer.size), o.x.n, hex(o.x.data.data, o.x.data.size));
    }
    {
        W o;
        uint8_t data[] = {9}, r[] = {1, 2, 3};
        memset(&o, 0, sizeof o);
        o.len = 5, o.w.n = 1, VEC(o.w.data, data), VEC(o.w.x.r, r), o.w.tail = 7;
        const char* s = ENC(W, &o);
        printf("CASE window %s %d %s\n", s, o.w.n, hex(o.w.data.data, o.w.data.size));
    }
    return 0;
}
"""


def run_llvm(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.ll").write_bytes(generate("llvm", ebm))
    (dir / "main.c").write_text(LLVM_MAIN)
    # no leak check: llvm frees no vector (ADR 0070)
    os.environ["ASAN_OPTIONS"] = "detect_leaks=0"
    return [["clang", "-g", "-fsanitize=address", "-Wall", "-Wextra", "-Wno-override-module", dir / "main.c", dir / "probe.ll", "-o", dir / "main"], [dir / "main"]]


RMW_MAIN = r"""import subprocess as sp
import sys

ebm2rmw, ebm = sys.argv[1], sys.argv[2]


def vec(name, values):
    return ";".join(f"{name}[+]={v}" for v in values)


# an object made by --modify-fields, encoded `count` times; --print-fields shows the fields after each
def enc(format, fields, show, count=1):
    r = sp.run([ebm2rmw, "-i", ebm, "--entry-point", format, "--modify-fields", ";".join(fields), "--encode-count", str(count),
                "--dump-output", "--print-fields", ";".join(show)], capture_output=True, text=True)
    runs, run = [], None
    for line in r.stdout.splitlines():
        if line.startswith("Encoded output (hex): "):
            run = [line.split(": ", 1)[1]]
            runs.append(run)
        elif line.startswith("Field "):
            if run is None:  # the encode failed: only the fields are printed
                run = ["error"]
                runs.append(run)
            run.append(line.split(": ", 1)[1] or "")
            if len(run) == len(show) + 1:
                run = None
    if r.returncode != 0 and r.returncode != 20:
        print(r.stdout, r.stderr, file=sys.stderr)
    return [" ".join(x) for x in runs] + ["(none)"] * count


runs = enc("P", ["n=5", vec("data", [9] * 5), vec("x.r", [1, 2, 3]), "tail=7"], ["n", "data"], 2)
print("CASE overwrite", runs[0])
print("CASE twice", runs[1])
print("CASE fail", enc("P", ["n=2", vec("data", [0xaa, 0xbb]), vec("x.r", [1] * 300)], ["n", "data"])[0])
print("CASE fixed", enc("F", ["x=4660"], ["data"])[0])
print("CASE fixed_fail", enc("G", ["data[0]=1", "data[1]=2", "data[2]=3", "x=5"], ["data"])[0])
print("CASE expr_ok", enc("E", ["n=1", vec("data", [9, 9]), "x=4660"], ["n", "data"])[0])
print("CASE expr_fail", enc("E", ["n=2", vec("data", [1, 2, 3, 4]), "x=5"], ["n", "data"])[0])
print("CASE nested", enc("N", ["m=1", vec("outer", [8]), "x.n=1", vec("x.data", [9]), vec("x.x.r", [1, 2, 3]), "x.tail=7"], ["m", "outer", "x.n", "x.data"])[0])
print("CASE window", enc("W", ["len=5", "w.n=1", vec("w.data", [9]), vec("w.x.r", [1, 2, 3]), "w.tail=7"], ["w.n", "w.data"])[0])
"""


def run_rmw(dir: pl.Path, ebm: pl.Path) -> list:
    # objects are made with --modify-fields, encoded with --encode-count and read back with --print-fields
    (dir / "main.py").write_text(RMW_MAIN)
    return [[sys.executable, dir / "main.py", WORK_DIR / "tool" / "ebm2rmw", ebm]]


ELIXIR_MAIN = """
# An encode cannot change the value that it is given: after one that succeeds, n and data are those
# that a decode reads from the bytes.
enc = fn m, o, show ->
  case m.encode(o) do
    {:ok, b} ->
      {:ok, after_, ""} = m.decode(b)
      Base.encode16(b, case: :lower) <> " " <> show.(after_)
    {:error, %{kind: :value}} -> "error " <> show.(o)
  end
end
hex = &Base.encode16(&1, case: :lower)
both = &"#{&1.n} #{hex.(&1.data)}"
data = &hex.(&1.data)
p = fn n, d, r, tail -> %{Probe.P.new() | n: n, data: d, x: %{Probe.Rest.new() | r: r}, tail: tail} end
o = p.(5, <<9, 9, 9, 9, 9>>, <<1, 2, 3>>, 7)
IO.puts("CASE overwrite " <> enc.(Probe.P, o, both))
IO.puts("CASE twice " <> enc.(Probe.P, o, both))
IO.puts("CASE fail " <> enc.(Probe.P, p.(2, <<0xAA, 0xBB>>, :binary.copy(<<1>>, 300), 0), both))
IO.puts("CASE fixed " <> enc.(Probe.F, %{Probe.F.new() | data: <<0, 0>>, x: 0x1234}, data))
IO.puts("CASE fixed_fail " <> enc.(Probe.G, %{Probe.G.new() | data: <<1, 2, 3>>, x: 5}, data))
IO.puts("CASE expr_ok " <> enc.(Probe.E, %{Probe.E.new() | n: 1, data: <<9, 9>>, x: 0x1234}, both))
IO.puts("CASE expr_fail " <> enc.(Probe.E, %{Probe.E.new() | n: 2, data: <<1, 2, 3, 4>>, x: 5}, both))
"""


def run_elixir(dir: pl.Path, ebm: pl.Path) -> list:
    (dir / "probe.ex").write_bytes(generate("elixir", ebm, ["--module-name", "Probe"]))
    (dir / "main.exs").write_text(ELIXIR_MAIN)
    return [["elixirc", "--warnings-as-errors", "-o", dir, dir / "probe.ex"], ["elixir", "-pa", dir, dir / "main.exs"]]


RUNNERS = {
    "python": run_python,
    **{f"go-{io}": run_go(io) for io in GO_ENCODE},
    "cpp": run_cpp,
    "rust": run_rust([]),
    "rust-zero-copy": run_rust(["--zero-copy"]),
    "ts": run_ts,
    "c": run_c(0),
    "c-grow": run_c(1),
    "c-emit": run_c(2),
    "llvm": run_llvm,
    "rmw": run_rmw,
    "elixir": run_elixir,
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-l", "--languages", default=",".join(RUNNERS))
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(WORK_DIR / "tool"), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    work = pl.Path(tempfile.mkdtemp(prefix="input_from_bytes_"))
    failed = []
    try:
        ebm = work / "probe.ebm"
        sp.run([WORK_DIR / "tool" / "ebmgen", "-i", HERE / "probe.bgn", "-o", ebm], check=True, capture_output=True)
        for lang in args.languages.split(","):
            dir = work / lang
            dir.mkdir()
            output = None
            for command in RUNNERS[lang](dir, ebm):
                r = sp.run(command, cwd=dir, capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"== {lang}: {' '.join(map(str, command))} failed\n{r.stdout}{r.stderr}")
                    output = None
                    break
                output = r.stdout
            if output is None:
                failed.append(lang)
                continue
            got = [line for line in output.splitlines() if line.startswith("CASE ")]
            for i, want in enumerate(EXPECTED + (C_MORE if lang.startswith("c-") or lang in ("c", "llvm", "rmw") else [])):
                line = got[i] if i < len(got) else "(missing)"
                result = "PASS" if line == want else "FAIL"
                print(f"{lang:15} {result} {line}" + ("" if result == "PASS" else f"   want: {want}"))
                if result != "PASS" and lang not in failed:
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
