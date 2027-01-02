#!/usr/bin/env python3
"""encode の範囲検査を外す設定 (backend/range_check.hpp)。

    python no_range_check_test.py go <nast2go>
    python no_range_check_test.py ts <nast2ts>

読む順 (file の先頭 > flag > 既定)、効かない所に書いた時の知らせ、外した時に隣の field が
壊れないことを見る。検査が在る時の値は width_test.py。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

FLAG = "--no-encode-range-check"
BODY = """
format Bits:
    a :u3
    b :u5

format Word:
    config.type = u16
    input.endian = config.endian.little
    input.bit_order = config.bit_order.msb
    a :u3
    b :u13

format Wide:
    a :u24
    b :u8

format Half:
    a :f16

format Single:
    a :f32

format List:
    n :u8
    items :[n]u8
    n < 4
"""
# (format, 入力, 入れる値, 検査を外した時の出力)。a だけが幅に入らない
VALUES = [("Bits", "00", 0x0A, "40"), ("Word", "0000", 0x0A, "0040"), ("Wide", "00000000", 0x1000002, "00000200"),
          ("Half", "0000", 1e30, "7c00")]
TS_VALUES = [("Single", "00000000", 1e39, "7f800000")]  # Go の float32 はこの値を持てない


def generate(tool, d, text, *flags):
    (d / "in.bgn").write_text(text, encoding="utf-8")
    r = subprocess.run([str(tool), str(d / "in.bgn"), *flags], capture_output=True, text=True, encoding="utf-8")
    return r.returncode, r.stdout, r.stderr


def run(lang, d, code):
    if lang == "ts":
        lines = ["import * as m from './gen.ts';", "const out: string[] = [];"]
        for fmt, data, value, _ in VALUES + TS_VALUES:
            lines.append(f"{{ const v = m.decode{fmt}Exact(Buffer.from('{data}', 'hex')); v.a = {value}; m.encodedSize{fmt}(v); out.push(Buffer.from(m.encode{fmt}(v)).toString('hex')); }}")
        lines.append("console.log(JSON.stringify(out));")
        name, main, cmd = "gen.ts", "main.ts", ["node", "main.ts"]
    else:
        lines = ["package main", 'import ("encoding/hex"; "encoding/json"; "os")', "func main() {", "\tout := []string{}"]
        for fmt, data, value, _ in VALUES:
            lines.append(f'\t{{ var v {fmt}; v.A = {value}; b, err := v.Append(nil); if err != nil {{ panic(err) }}; out = append(out, hex.EncodeToString(b)) }}')
        lines += ["\tjson.NewEncoder(os.Stdout).Encode(out)", "}"]
        (d / "go.mod").write_text("module opt\n\ngo 1.21\n", encoding="utf-8")
        name, main, cmd = "gen.go", "main.go", ["go", "run", "gen.go", "main.go"]
    (d / name).write_text(code, encoding="utf-8")
    (d / main).write_text("\n".join(lines) + "\n", encoding="utf-8")
    r = subprocess.run(cmd, cwd=d, capture_output=True, text=True, encoding="utf-8")
    return json.loads(r.stdout) if r.returncode == 0 else r.stderr


def check_native_float_cast(lang, tool, d):
    """f32(x) の範囲の検査を外す設定も、読む順は同じ。"""
    body = "format Cast:\n    d :f64\n    s :f32\n    s == f32(d)\n    h :f16\n    h == f16(d)\n"
    name, flag = f"config.{lang}.native_float_cast", "--native-float-cast"
    code = {
        "ts": "import * as m from './gen.ts';\nlet s = 'ok';\ntry { m.decodeCastExact(Buffer.from('@', 'hex')); } catch (e) { s = (e as Error).message; }\nconsole.log(JSON.stringify(s));\n",
        "go": 'package main\nimport ("encoding/hex"; "encoding/json"; "os")\nfunc main() {\n\tb, _ := hex.DecodeString("@")\n\tvar v Cast\n\ts := "ok"\n\tif _, err := v.Decode(b); err != nil { s = err.Error() }\n\tjson.NewEncoder(os.Stdout).Encode(s)\n}\n',
    }[lang].replace("@", "7e37e43c8800759c" + "7f800000" + "7c00")  # 1e300 と無限大
    problems = []
    for label, text, flags, checked in (("default", body, [], True), ("flag", body, [flag], False), ("true", f"{name} = true\n{body}", [], False), ("false over the flag", f"{name} = false\n{body}", [flag], True)):
        _, out, err = generate(tool, d, text, *flags)
        (d / f"gen.{lang}").write_text(out, encoding="utf-8")
        (d / f"main.{lang}").write_text(code, encoding="utf-8")
        (d / "go.mod").write_text("module opt\n\ngo 1.21\n", encoding="utf-8")
        r = subprocess.run(["node", "main.ts"] if lang == "ts" else ["go", "run", "gen.go", "main.go"], cwd=d, capture_output=True, text=True, encoding="utf-8")
        got = json.loads(r.stdout) if r.returncode == 0 else r.stderr
        if ("d does not fit in f32" not in got) if checked else got != "ok":
            problems.append(f"native_float_cast, {label}: {got} {err}")
    return problems


def check_no_peek_check(lang, tool, d):
    """input.peek の値と次に書く値の検査を外す設定。読む順は同じで、外すと次の値をそのまま書く。"""
    body = "format Ahead:\n    next :u8(input.peek = true)\n    a :u8\n    a < 9\n"
    name, flag = f"config.{lang}.no_peek_check", "--no-peek-check"
    code = {
        "ts": "import * as m from './gen.ts';\nconst v = m.decodeAheadExact(Buffer.from('05', 'hex')); v.a = 7;\nlet s = '';\ntry { s = Buffer.from(m.encodeAhead(v)).toString('hex'); } catch (e) { s = (e as Error).message; }\nconsole.log(JSON.stringify(s));\n",
        "go": 'package main\nimport ("encoding/hex"; "encoding/json"; "os")\nfunc main() {\n\tv := Ahead{Next: 5, A: 7}\n\tb, err := v.Append(nil)\n\ts := hex.EncodeToString(b)\n\tif err != nil { s = err.Error() }\n\tjson.NewEncoder(os.Stdout).Encode(s)\n}\n',
    }[lang]
    problems = []
    for label, text, flags, checked in (("default", body, [], True), ("flag", body, [flag], False), ("true", f"{name} = true\n{body}", [], False), ("false over the flag", f"{name} = false\n{body}", [flag], True)):
        _, out, err = generate(tool, d, text, *flags)
        (d / f"gen.{lang}").write_text(out, encoding="utf-8")
        (d / f"main.{lang}").write_text(code, encoding="utf-8")
        (d / "go.mod").write_text("module opt\n\ngo 1.21\n", encoding="utf-8")
        r = subprocess.run(["node", "main.ts"] if lang == "ts" else ["go", "run", "gen.go", "main.go"], cwd=d, capture_output=True, text=True, encoding="utf-8")
        got = json.loads(r.stdout) if r.returncode == 0 else r.stderr
        if ("next == " not in got) if checked else got != "07":
            problems.append(f"no_peek_check, {label}: {got} {err}")
    return problems


def main():
    lang, tool = sys.argv[1], pathlib.Path(sys.argv[2]).resolve()
    key = f"config.{lang}.no_encode_range_check"
    problems = []
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        for label, text, flags, checked in (
            ("default", BODY, [], True), ("flag", BODY, [FLAG], False),
            ("true", f"{key} = true\n{BODY}", [], False), ("false over the flag", f"{key} = false\n{BODY}", [FLAG], True),
        ):
            code, out, err = generate(tool, d, text, *flags)
            if code or "skipped " in err or ("does not fit in" in out) != checked:
                problems.append(f"{label}: exit {code}, checks written: {'does not fit in' in out}, want {checked}\n{err}")
            if "assertion failed" not in out:
                problems.append(f"{label}: the check of an assert is gone")
            if label == "flag":
                got = run(lang, d, out)
                want = [v[3] for v in VALUES + (TS_VALUES if lang == "ts" else [])]
                if got != want:
                    problems.append(f"written without the check: {got}, want {want}")
        for label, text, want in (
            ("not a bool", f"{key} = 1\n{BODY}", f"{key} takes true or false"),
            ("twice", f"{key} = true\n{key} = false\n{BODY}", f"{key} is set twice"),
            ("in a format", BODY + f"\nformat F:\n    {key} = true\n    x :u3\n    y :u5\n", f"{key} must be written at the top of the file"),
        ):
            code, out, err = generate(tool, d, text)
            if not code or want not in err:
                problems.append(f"{label}: exit {code}, {err!r}, want {want!r}")
        (d / "sub.bgn").write_text(f"{key} = true\nformat Sub:\n    a :u24\n", encoding="utf-8")
        code, out, err = generate(tool, d, 'sub ::= config.import("sub.bgn")\nformat Main:\n    s :sub.Sub\n')
        if code or "does not fit in" not in out or "in an imported file has no effect" not in err:
            problems.append(f"imported: exit {code}, {err!r}")
        problems += check_native_float_cast(lang, tool, d)
        problems += check_no_peek_check(lang, tool, d)
    if problems:
        sys.exit("\n".join(problems))


if __name__ == "__main__":
    main()
