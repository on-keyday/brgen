#!/usr/bin/env python3
"""終わりの印までの配列の中の印と、文字列の field の値を encode が見る (ADR 0093)。

    python mark_in_data_test.py go <nast2go>
    python mark_in_data_test.py ts <nast2ts>

値を入れて encode し、断るか、書いた byte を見る。--no-terminator-check / --no-literal-check
(と config.<lang>.*) で外すと、そのまま書く。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

BODY = """
format Zero:
    text :[..]u8
    :"\\0"

format Abab:
    text :[..]u8
    mark :"abab"

format Words:
    items :[..]u16
    :"ab"

format Long:
    items :[..]u16
    :"aaa"

format Item:
    n :u8
    data :[n]u8

format Items:
    items :[..]Item
    :"\\x02ab"

format Inner:
    text :[..]u8
    :"\\r\\n"

format Sub:
    n :u8
    inner :Inner(input = input.subrange(n))
    end :u8

format Magic:
    magic :"PNG"
    n :u8
"""

T, L = "the array has the string that ends it", "literal"
# (format, 値, 検査が在る時 (断る理由か書いた byte)、両方外した時)
CASES = [
    ("Zero", {"text": b"ab"}, "616200", "616200"),
    ("Zero", {"text": b""}, "00", "00"),
    ("Zero", {"text": b"a\0b"}, T, "61006200"),
    ("Zero", {"text": b"a\0"}, T, "610000"),
    ("Abab", {"text": b"xaba", "mark": b"abab"}, "7861626161626162", "7861626161626162"),
    ("Abab", {"text": b"ab", "mark": b"abab"}, T, "616261626162"),
    ("Abab", {"text": b"xabab", "mark": b"abab"}, T, "786162616261626162"),
    ("Abab", {"text": b"b", "mark": b"abab"}, "6261626162", "6261626162"),
    ("Words", {"items": [0x6162]}, T, "61626162"),
    ("Words", {"items": [0x0061, 0x6200]}, "006162006162", "006162006162"),
    ("Long", {"items": [0x6161]}, T, "6161616161"),
    ("Long", {"items": [0x7861]}, "7861616161", "7861616161"),
    ("Items", {"items": [b"xy", b"ab"]}, T, "027879026162026162"),
    ("Items", {"items": [b"\2ab"]}, "03026162026162", "03026162026162"),
    ("Sub", {"n": 5, "inner": b"a\r\n", "end": 9}, T, "05610d0a0d0a09"),
    ("Sub", {"n": 3, "inner": b"\r", "end": 9}, "030d0d0a09", "030d0d0a09"),
    ("Magic", {"magic": b"PNG", "n": 1}, "504e4701", "504e4701"),
    ("Magic", {"magic": b"\0\0\0", "n": 1}, "504e4701", "504e4701"),
    ("Magic", {"n": 1}, "504e4701", "504e4701"),
    ("Magic", {"magic": b"PNH", "n": 1}, L, "504e4701"),
]


def go_value(fmt, v):
    def raw(b):
        return "[]byte{" + ", ".join(str(c) for c in b) + "}"
    parts = []
    for k, x in v.items():
        name = k[0].upper() + k[1:]
        if k in ("magic", "mark"):
            x = f"[{len(x)}]byte{{{', '.join(str(c) for c in x)}}}"
        elif k == "inner":
            x = f"Inner{{Text: {raw(x)}}}"
        elif fmt == "Items":
            x = "[]Item{" + ", ".join(f"{{N: {len(b)}, Data: {raw(b)}}}" for b in x) + "}"
        elif isinstance(x, bytes):
            x = raw(x)
        elif isinstance(x, list):
            x = "[]uint16{" + ", ".join(map(str, x)) + "}"
        parts.append(f"{name}: {x}")
    return f"{fmt}{{{', '.join(parts)}}}"


def ts_value(fmt, v):
    def raw(b):
        return "new Uint8Array([" + ", ".join(str(c) for c in b) + "])"
    parts = []
    for k, x in {**({"mark": b""} if fmt == "Abab" else {"magic": b""} if fmt == "Magic" else {}), **v}.items():
        if k == "inner":
            x = f"{{ text: {raw(x)} }}"
        elif fmt == "Items":
            x = "[" + ", ".join(f"{{ n: {len(b)}, data: {raw(b)} }}" for b in x) + "]"
        elif isinstance(x, bytes):
            x = raw(x)
        parts.append(f"{k}: {x}")
    return "{ " + ", ".join(parts) + " }"


def run(lang, tool, d, text, *flags):
    (d / "in.bgn").write_text(text, encoding="utf-8")
    r = subprocess.run([str(tool), str(d / "in.bgn"), *flags], capture_output=True, text=True, encoding="utf-8")
    if r.returncode or "skipped " in r.stderr:
        sys.exit(f"{tool}: exit {r.returncode}\n{r.stderr}")
    if lang == "ts":
        lines = ["import * as m from './gen.ts';", "const out: string[] = [];"]
        for fmt, value, *_ in CASES:
            lines.append(f"try {{ out.push(Buffer.from(m.encode{fmt}({ts_value(fmt, value)})).toString('hex')); }} catch (e) {{ out.push((e as Error).message); }}")
        lines.append("console.log(JSON.stringify(out));")
        cmd = ["node", "main.ts"]
    else:
        lines = ["package main", 'import ("encoding/hex"; "encoding/json"; "os")', "func main() {", "\tout := []string{}",
                 "\tadd := func(b []byte, err error) { if err != nil { out = append(out, err.Error()) } else { out = append(out, hex.EncodeToString(b)) } }"]
        for fmt, value, *_ in CASES:
            lines.append(f"\t{{ v := {go_value(fmt, value)}; add(v.Append(nil)) }}")
        lines += ["\tjson.NewEncoder(os.Stdout).Encode(out)", "}"]
        (d / "go.mod").write_text("module mark\n\ngo 1.21\n", encoding="utf-8")
        cmd = ["go", "run", "gen.go", "main.go"]
    (d / f"gen.{lang}").write_text(r.stdout, encoding="utf-8")
    (d / f"main.{lang}").write_text("\n".join(lines) + "\n", encoding="utf-8")
    r = subprocess.run(cmd, cwd=d, capture_output=True, text=True, encoding="utf-8")
    if r.returncode:
        sys.exit(r.stderr)
    return json.loads(r.stdout)


def main():
    lang, tool = sys.argv[1], pathlib.Path(sys.argv[2]).resolve()
    literal = "magic == " if lang == "go" else 'expected "PNG"'
    off = ("--no-terminator-check", "--no-literal-check")
    keys = tuple(f"config.{lang}.{f[2:].replace('-', '_')}" for f in off)
    problems = []
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        for label, text, flags, mark, lit in (
            ("default", BODY, (), True, True),
            ("both off", BODY, off, False, False),
            ("config", f"{keys[0]} = true\n{BODY}", (), False, True),
            ("config over the flag", f"{keys[1]} = false\n{BODY}", off, False, True),
        ):
            got = run(lang, tool, d, text, *flags)
            for (fmt, value, checked, unchecked), g in zip(CASES, got):
                on = {T: mark, L: lit}.get(checked, True)
                want = {T: T, L: literal}.get(checked, checked) if on else unchecked
                if want not in g if want in (T, literal) else g != want:
                    problems.append(f"{label}: {fmt} {value}: {g}, want {want}")
    print("\n".join(problems) or f"{lang}: {len(CASES)} values, 4 settings: ok")
    sys.exit(bool(problems))


if __name__ == "__main__":
    main()
