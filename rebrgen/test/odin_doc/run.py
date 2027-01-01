#!/usr/bin/env python3
"""Runs the examples of the Odin output (web/doc/content/docs/rebrgen/odin_output.md) as they are written.

The .bgn between `<!-- odin_bgn begin -->` and its end is generated as the package frame, and the code between
`<!-- odin_example begin -->` and its end (the package reader) reads a stream cut at every place. What the page says
of decode, encode, the errors, the memory, the getters and setters and two files in one program is checked, too.
The program is compiled as it is and with -o:speed -no-bounds-check (the page says the results are the same), and it
fails if memory is left or freed twice.

Usage (from rebrgen/, after the tools are built into tool/):

    python test/odin_doc/run.py [--keep]
"""

import argparse
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
TOOLS = pl.Path(os.environ.get("EBM_TOOL_DIR", WORK_DIR / "tool"))
DOC = WORK_DIR.parent / "web" / "doc" / "content" / "docs" / "rebrgen" / "odin_output.md"
ODIN = shutil.which("odin") or os.environ.get("ODIN") or "odin"

# a second package in the same program
OTHER = """
format Other:
    a :u16
    b :[a]u8
    c :[2]u32

format Chain:
    value :u8
    if value == 255:
        next :Chain

format Opt:
    tag :u8
    if tag == 1:
        a :u16
    else:
        b :u8
"""

# assert is not used: the checks are the same in both builds
MAIN = r"""package main

import "base:runtime"
import "core:bytes"
import "core:fmt"
import "core:mem"
import "core:os"
import "./frame"
import "./other"
import "./reader"

check :: proc(c: bool, what: string, loc := #caller_location) {
	if !c {
		fmt.eprintln("failed:", what, loc)
		os.exit(1)
	}
}

failure :: proc(data: string) -> frame.Failure {
	v, size, err := frame.decode_Message(transmute([]u8)data)
	f, ok := err.(frame.Failure)
	check(ok && size == 0 && v.body == nil, "a failure leaves nothing")
	return f
}

same :: proc(a, b: frame.Message) -> bool {
	return a.kind == b.kind && a.length == b.length && bytes.equal(a.body[:], b.body[:])
}

messages :: proc() {
	a := frame.Message{kind = .text, length = 5}
	defer frame.destroy(&a)
	append(&a.body, "hello")
	b := frame.Message{kind = .number, length = 4}
	defer frame.destroy_Message(&b)
	append(&b.body, 1, 2, 3, 4)

	x, x_err := frame.encode_Message(&a)
	check(x_err == nil, "encode")
	defer delete(x)
	stream: [dynamic]u8
	defer delete(stream)
	append(&stream, ..x)
	check(frame.append_Message(&stream, &b) == nil, "append")
	check(bytes.equal(stream[:len(x)], x) && len(stream) == len(x) + 7, "append is after the rest")
	append(&stream, ..x)

	// the rest is not an error
	{
		v, size, err := frame.decode_Message(stream[:])
		defer frame.destroy(&v)
		check(err == nil && size == len(x) && size != len(stream) && same(v, a), "decode")
		w, next, next_err := frame.decode_Message(stream[size:])
		defer frame.destroy(&w)
		check(next_err == nil && next == 7 && same(w, b), "decode of the next")
	}
	{
		buf: [8]u8
		size, err := frame.encode_into_Message(&a, buf[:])
		check(err == nil && size == 8 && bytes.equal(buf[:], x), "encode_into")
		_, short := frame.encode_into_Message(&a, buf[:7])
		f, ok := short.(frame.Failure)
		check(ok && f.kind == .Short_Output, "Short_Output")
	}
	{
		f := failure("\x01\x00\x05h")
		check(f.kind == .Short_Input && f.path == "Message.body" && f.offset == 3 && f.needed == 4, "Short_Input")
		text := frame.error_text(f)
		defer delete(text)
		check(len(text) > len("Message.body: ") && text[:14] == "Message.body: ", "error_text")
		g := failure("\x02\x00\x05hello")
		check(g.kind == .Invalid && g.path == "Message.length" && g.offset == -1 && g.needed == 0, "Invalid")
	}
	{
		c, clone_err := frame.clone(a)
		check(clone_err == nil, "clone")
		defer frame.destroy(&c)
		c.body[0] = 'j'
		check(a.body[0] == 'h', "clone is deep")
		c.length = 4
		before := len(stream)
		f, ok := frame.append_Message(&stream, &c).(frame.Failure)
		check(ok && f.kind == .Value && f.offset == -1 && len(stream) == before, "Value, and out is as it was")
	}
	{
		d: frame.Message
		defer frame.destroy(&d)
		body: [dynamic]u8
		defer delete(body)
		append(&body, 1, 2, 3)
		set, err := frame.Message_set_body(&d, body)
		check(set && err == nil && d.length == 3, "setter")
		body[0] = 9
		check(d.body[0] == 1, "the setter copies")
		resize(&body, 0x10000)
		set, err = frame.Message_set_body(&d, body)
		check(!set && err == nil && d.length == 3, "setter of a long value")
	}
	// a value that the enum has no name for, and the decoded value does not share the input
	{
		input := [4]u8{9, 0, 1, 'x'}
		m, _, err := frame.decode_Message(input[:])
		defer frame.destroy(&m)
		input[3] = 'y'
		check(err == nil && m.kind == frame.Kind(9) && m.body[0] == 'x', "decode copies")
	}
	// the failure of the allocator, and an arena
	{
		_, _, err := frame.decode_Message(x, runtime.nil_allocator())
		_, ok := err.(runtime.Allocator_Error)
		check(ok, "the failure of the allocator")
		buf: [1024]u8
		arena: mem.Arena
		mem.arena_init(&arena, buf[:])
		v, _, arena_err := frame.decode_Message(x, mem.arena_allocator(&arena))
		check(arena_err == nil && same(v, a), "arena")
	}
	for size in 1 ..= len(stream) {
		r: reader.Reader
		defer delete(r.kept)
		got: [dynamic]frame.Message
		defer {
			for &m in got {
				frame.destroy(&m)
			}
			delete(got)
		}
		for p := 0; p < len(stream); p += size {
			check(reader.feed(&r, stream[p:min(p + size, len(stream))], &got) == nil, "feed")
		}
		check(len(got) == 3 && same(got[0], a) && same(got[1], b) && same(got[2], a), "feed")
	}
	{
		r: reader.Reader
		defer delete(r.kept)
		got: [dynamic]frame.Message
		defer delete(got)
		bad := "\x02\x00\x05hello"
		err, ok := reader.feed(&r, transmute([]u8)bad, &got).(frame.Error)
		f, is_failure := err.(frame.Failure)
		check(ok && is_failure && f.kind == .Invalid && len(got) == 0, "feed of a wrong input")
	}
}

others :: proc() {
	data := "\x00\x01x\x00\x00\x00\x01\x00\x00\x00\x02"
	{
		o, size, err := other.decode_Other(transmute([]u8)data)
		defer other.destroy(&o)
		check(err == nil && size == 11 && o.c == {1, 2}, "other")
	}
	// a format that holds itself is a pointer
	{
		c, size, err := other.decode_Chain({255, 255, 7})
		defer other.destroy(&c)
		check(err == nil && size == 3, "chain")
		next, _ := other.Chain_next(&c)
		check(next != nil && next.value == 255, "chain")
		copied, clone_err := other.clone(c)
		defer other.destroy(&copied)
		next.value = 8
		of_copy, _ := other.Chain_next(&copied)
		check(clone_err == nil && of_copy.value == 255, "chain clone")
	}
	// a field in a condition
	{
		o, _, err := other.decode_Opt({1, 0, 5})
		defer other.destroy(&o)
		a, _ := other.Opt_a(&o)
		b, _ := other.Opt_b(&o)
		_, has_b := b.?
		check(err == nil && a.? == 5 && !has_b, "getter")
		p: other.Opt
		defer other.destroy(&p)
		set, _ := other.Opt_set_a(&p, 3)
		check(!set, "setter before the tag")
		p.tag = 1
		set, _ = other.Opt_set_a(&p, 3)
		out, out_err := other.encode(&p)
		defer delete(out)
		check(set && out_err == nil && bytes.equal(out, {1, 0, 3}), "setter")
	}
}

main :: proc() {
	tracking: mem.Tracking_Allocator
	mem.tracking_allocator_init(&tracking, context.allocator)
	tracking.bad_free_callback = mem.tracking_allocator_bad_free_callback_add_to_array
	{
		context.allocator = mem.tracking_allocator(&tracking)
		messages()
		others()
	}
	check(len(tracking.allocation_map) == 0, "memory is left")
	check(len(tracking.bad_free_array) == 0, "memory is freed twice")
	fmt.println("all passed")
}
"""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    os.environ["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, [str(TOOLS), str(WORK_DIR.parent / "tool"), os.environ.get("LD_LIBRARY_PATH")]))
    text = DOC.read_text(encoding="utf-8")
    parts = {}
    for name in ("odin_bgn", "odin_example"):
        m = re.search(rf"<!-- {name} begin -->\s*```\w*\n(.*?)```\s*<!-- {name} end -->", text, re.S)
        if not m:
            print(f"no {name} in {DOC}")
            return 1
        parts[name] = m.group(1)
    work = pl.Path(tempfile.mkdtemp(prefix="odin_doc_"))
    try:
        for name in ("frame", "other", "reader"):
            (work / name).mkdir()
        (work / "frame.bgn").write_text(parts["odin_bgn"], encoding="utf-8")
        (work / "other.bgn").write_text(OTHER, encoding="utf-8")
        (work / "reader" / "reader.odin").write_text(parts["odin_example"], encoding="utf-8")
        (work / "main.odin").write_text(MAIN, encoding="utf-8")
        for name in ("frame", "other"):
            sp.run([TOOLS / "ebmgen", "-i", work / f"{name}.bgn", "-o", work / f"{name}.ebm"], check=True, capture_output=True)
            sp.run([TOOLS / "ebm2odin", "--package-name", name, "-i", work / f"{name}.ebm", "-o", work / name / f"{name}.odin"], check=True, capture_output=True)
        for flags in ([], ["-o:speed", "-no-bounds-check"]):
            for c in ([ODIN, "build", ".", "-out:main", *flags], ["./main"]):
                r = sp.run(c, cwd=work, capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"{' '.join(map(str, c))} failed\n{(r.stdout + r.stderr)[-3000:]}")
                    return 1
            print(("-o:speed -no-bounds-check: " if flags else "") + r.stdout.strip())
    finally:
        if args.keep:
            print(f"work directory: {work}")
        else:
            shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())
