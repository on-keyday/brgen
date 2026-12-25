#!/usr/bin/env python3
"""末尾の `[..]T(v)` の前の値が v で終わる値は、encode と encodedSize が断ること (ADR 0055)。

    python trailing_border_test.py go <nast2go> <testdata/values/trailing_repeat.bgn>
    python trailing_border_test.py ts <nast2ts> <testdata/values/trailing_repeat.bgn>

そのまま書くと、読んだ時に別の区切りになる。読んで書き戻す試験では、この値は現れない。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

# (format, 正しい入力, 変える field, 値, 書けるか)。値の列は byte 列。"" は空
CASES = [
    ("Zeros", "0715", "kind", 0, False),
    ("Zeros", "0715", "kind", 1, True),
    ("Only", "0700", "content", [7, 0], False),
    ("Only", "0700", "content", [0, 7], True),
    ("Only", "0700", "content", [], True),
    ("Values", "07010120", "mark", [0x20, 1], True),
    ("Values", "07010120", "mark", [1, 0x20], False),
    ("Values", "07010120", "mark", [1, 0x2F], True),
    ("Words", "0700010100", "last", 0x0100, False),
    ("Words", "0700010100", "last", 0x0001, True),
    ("LastByte", "0701000000", "count", 0xFF000000, False),
    ("LastByte", "0701000000", "count", 0x00FFFFFF, True),
    ("Signed", "0700000001", "last", -2, False),
    ("Signed", "0700000001", "last", 2, True),
    ("Long", "070000000000000002", "last", 1, False),
    ("Long", "070000000000000002", "last", 256, True),
    ("Enums", "070000", "last", 1, False),
    ("WordsBefore", "0701", "content", [0x0100], False),
    ("WordsBefore", "0701", "content", [0x0001], True),
]


def run_ts(tool, source, d, flags):
    subprocess.run([tool, "-i", source, "-o", d / "gen.ts", *flags], capture_output=True, check=True)
    big = "--use-bigint" in flags
    lines = ["import * as m from './gen.ts';", "const out: string[][] = [];",
             "const message = (f: () => unknown) => { try { f(); return ''; } catch (e) { return String(e); } };"]
    for fmt, data, field, value, _ in CASES:
        text = f"{value}n" if fmt == "Long" and big else str(value)
        if isinstance(value, list) and fmt != "WordsBefore":
            text = f"new Uint8Array({value})"
        lines.append(f"{{ const v: any = m.decode{fmt}Exact(new Uint8Array(Buffer.from('{data}', 'hex'))); v.{field} = {text};"
                     f" out.push([message(() => m.encode{fmt}(v)), message(() => m.encodedSize{fmt}(v))]); }}")
    (d / "main.ts").write_text("\n".join(lines) + "\nconsole.log(JSON.stringify(out));\n", encoding="utf-8")
    return ["node", d / "main.ts"]


def run_go(tool, source, d, flags):
    subprocess.run([tool, "-i", source, "-o", d / "gen.go", "--package", "main", *flags], capture_output=True, check=True)
    lines = ["package main", 'import ("encoding/hex"; "encoding/json"; "os")', "func text(err error) string { if err != nil { return err.Error() }; return \"\" }",
             "func main() {", "\tout := [][]string{}"]
    for fmt, data, field, value, _ in CASES:
        text = str(value)
        if isinstance(value, list):
            kind = "[2]uint8" if field == "mark" else "[]uint16" if fmt == "WordsBefore" else "[]uint8"
            text = f"{kind}{{{', '.join(map(str, value))}}}"
        lines.append(f"\t{{ b, _ := hex.DecodeString(\"{data}\"); var v {fmt}; if _, err := v.Decode(b); err != nil {{ panic(err) }}; v.{field.capitalize()} = {text};"
                     " _, e := v.Append(nil); _, s := v.EncodedSize(); out = append(out, []string{text(e), text(s)}) }")
    (d / "main.go").write_text("\n".join(lines) + "\n\tjson.NewEncoder(os.Stdout).Encode(out)\n}\n", encoding="utf-8")
    (d / "go.mod").write_text("module border\n\ngo 1.21\n", encoding="utf-8")
    return ["go", "run", "."]


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    problems = []
    for flags in ([[]] if lang == "go" else [[], ["--use-bigint"]]):
        with tempfile.TemporaryDirectory() as tmp:
            d = pathlib.Path(tmp)
            r = subprocess.run((run_go if lang == "go" else run_ts)(tool, source, d, flags), cwd=d, capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            sys.exit(r.stderr)
        for case, messages in zip(CASES, json.loads(r.stdout), strict=True):
            for what, message in zip(("encode", "encodedSize"), messages):
                if ("assertion failed" in message) == case[4] or bool(message) == case[4]:
                    problems.append(f"{case} {flags}: {what} says {message!r}")
    if problems:
        sys.exit("\n".join(problems))


if __name__ == "__main__":
    main()
