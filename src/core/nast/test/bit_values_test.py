#!/usr/bin/env python3
"""ビット群の field の値を、nast2go / nast2ts の生成した code と参照実装で比べる。

    python bit_values_test.py go <nast2go> <bit_values.bgn>
    python bit_values_test.py ts <nast2ts> <bit_values.bgn>

unictest は往復 (読んで書き戻す) を見るので、field の順や bit 順を読む側と書く側で同じだけ
誤ると通ってしまう。ここは FORMATS に並びを書き、整数から切り出した値と比べる。
各入力で確かめること: 読んだ値、読んだ長さ、書き戻した byte 列、数えるだけの口の長さ。
"""
import json
import pathlib
import random
import subprocess
import sys
import tempfile

NATIVE = sys.byteorder

# 名前 -> (bit 順 big (msb から) / little (lsb から), [(field, bit 幅, 符号つきか, 要素の数 (配列でなければ None), 期待値)])
FORMATS = {
    "NativeOne": (NATIVE, [("a", 3, False, None, None), ("b", 5, False, None, None)]),
    "NativeExpected": (NATIVE, [("a", 3, False, None, 5), ("b", 5, False, None, None)]),
    "BitArrayFlat": ("big", [("a", 2, False, None, None), ("xs", 1, False, 6, None), ("ys", 4, False, 2, None),
                             ("zs", 6, True, 4, None)]),
    "BitArrayLittle": ("little", [("a", 3, False, None, None), ("xs", 3, False, 7, None), ("b", 8, False, None, None)]),
    "BitArrayAligned": ("big", [("xs", 1, False, 16, None), ("b", 8, False, None, None)]),
    "BitArrayWide": ("big", [("prefix", 10, False, None, None), ("xs", 1, False, 54, None), ("ys", 5, False, 16, None),
                             ("b", 16, False, None, None)]),
    "BitArrayExpected": ("big", [("a", 4, False, None, None), ("zeros", 1, False, 4, 0), ("b", 4, True, 2, 3)]),
    "NegativeExpected": ("big", [("a", 8, True, None, -1), ("b", 4, True, None, -2), ("c", 4, False, None, None),
                                 ("d", 16, True, None, -300), ("e", 8, True, 2, -3), ("f", 24, True, None, -7),
                                 ("g", 4, True, 2, -1), ("h", 8, False, None, None)]),
    # "_" で始まる名前は .bgn では名前が無い (値には出ない)
    "UnnamedExpected": ("big", [("_a", 8, True, None, -1), ("_b", 16, False, 2, 7), ("_c", 4, True, 2, -1),
                                ("_d", 8, True, 4, -5), ("_e", 24, True, None, -7), ("a", 8, False, None, None)]),
    "SignedWidths": ("big", [("a", 24, True, None, None), ("b", 24, True, 2, None), ("c", 40, True, None, None)]),
    "SignedWidthsLittle": ("little", [("a", 24, True, None, None), ("c", 48, True, None, None)]),
    "BitArrayNative": (NATIVE, [("xs", 3, False, 2, None), ("b", 2, False, None, None)]),
}
RANDOM_INPUTS = 60

# 分岐を跨ぐ群。先頭の 4 bit (sel) が 0 かどうかで並びが変わる。名前 -> (sel == 0 の並び, それ以外の並び)。
ROUTED = {
    "BitArrayRouted": ([("sel", 4, False, None, None), ("a", 1, False, 2, None), ("xs", 2, False, 5, None)],
                       [("sel", 4, False, None, None), ("b", 5, False, 2, None), ("xs", 2, False, 5, None)]),
}


def cells(fields):
    """並びの順に (field, 要素の番号, bit 幅, 符号つきか, 期待値)。"""
    for name, bits, signed, count, expected in fields:
        for i in range(1 if count is None else count):
            yield name, None if count is None else i, bits, signed, expected


def unpack(order, fields, data):
    total = len(data) * 8
    whole = int.from_bytes(data, order)
    out, pos = {}, 0
    for name, i, bits, signed, _ in cells(fields):
        v = (whole >> (total - pos - bits if order == "big" else pos)) & ((1 << bits) - 1)
        if signed and v >> (bits - 1):
            v -= 1 << bits
        pos += bits
        if i is None:
            out[name] = v
        else:
            out.setdefault(name, []).append(v)
    return out


def pack(order, fields, values):
    total = sum(bits for _, _, bits, _, _ in cells(fields))
    whole, pos = 0, 0
    for name, i, bits, _, _ in cells(fields):
        v = values[name] if i is None else values[name][i]
        whole |= (v & ((1 << bits) - 1)) << (total - pos - bits if order == "big" else pos)
        pos += bits
    return whole.to_bytes(total // 8, order)


def satisfy(order, fields, data):
    """期待値のある field を期待値にした byte 列。"""
    values = unpack(order, fields, data)
    for name, _, _, count, expected in fields:
        if expected is not None:
            values[name] = expected if count is None else [expected] * count
    return pack(order, fields, values)


def make_routed_cases():
    rng = random.Random(20261226)
    out = []
    for name, arms in ROUTED.items():
        for arm, fields in enumerate(arms):
            bits = sum(b for _, _, b, _, _ in cells(fields))
            assert bits % 8 == 0, name
            for d in [(1 << k).to_bytes(bits // 8, "big") for k in range(bits)] + [rng.randbytes(bits // 8) for _ in range(300)]:
                if (d[0] >> 4 == 0) == (arm == 0):
                    out.append({"format": name, "data": d.hex(), "bad": False, "value": unpack("big", fields, d)})
    return out


def make_cases():
    rng = random.Random(20261225)
    out = []
    for name, (order, fields) in FORMATS.items():
        bits = sum(b for _, _, b, _, _ in cells(fields))
        assert bits % 8 == 0, name
        n = bits // 8
        # 1 だけ立てた入力は、どの bit がどの field / 要素に入るかを 1 つずつ確かめる
        datas = [bytes(n), b"\xff" * n] + [(1 << k).to_bytes(n, "big") for k in range(bits)]
        datas += [rng.randbytes(n) for _ in range(RANDOM_INPUTS)]
        for d in datas:
            out.append({"format": name, "data": satisfy(order, fields, d).hex(), "bad": False})
        if any(e is not None for *_, e in fields):
            for d in datas:
                if satisfy(order, fields, d) != d:
                    out.append({"format": name, "data": d.hex(), "bad": True})
    return out


GO_MAIN = """package main

import (
	"encoding/hex"
	"encoding/json"
	"os"
)

type result struct {
	Value any
	Read int
	Encoded string
	Size int
	DecodeError string
	EncodeError string
	SizeError string
}

type codec interface {
	DecodeSlice([]byte, *int) error
	Append([]byte) ([]byte, error)
	EncodedSize() (int, error)
}

func text(err error) string {
	if err != nil {
		return err.Error()
	}
	return ""
}

func one(v codec, data []byte) (r result) {
	r.DecodeError = text(v.DecodeSlice(data, &r.Read))
	out, err := v.Append(nil)
	r.EncodeError = text(err)
	r.Encoded = hex.EncodeToString(out)
	r.Size, err = v.EncodedSize()
	r.SizeError = text(err)
	r.Value = v
	return r
}

func main() {
	var in []struct{ Format, Data string }
	if err := json.NewDecoder(os.Stdin).Decode(&in); err != nil {
		panic(err)
	}
	out := []result{}
	for _, c := range in {
		data, _ := hex.DecodeString(c.Data)
		switch c.Format {
@CASES@		default:
			panic("unknown format " + c.Format)
		}
	}
	if err := json.NewEncoder(os.Stdout).Encode(out); err != nil {
		panic(err)
	}
}
"""

# decodeX は期待値の違う入力で値を返さないので、悪い値を書く試験は良い値を書き換えて作る
# (Go は途中まで読んだ値が残るので、そのまま書かせる)。
TS_MAIN = """import * as gen from './gen.ts';
import { readFileSync } from 'node:fs';
const input = JSON.parse(readFileSync(0, 'utf-8'));
const text = (f: () => void) => { try { f(); return ''; } catch (e) { return String(e) || 'error'; } };
const out = input.map((c: any) => {
    const g = gen as any;
    const data = new Uint8Array(Buffer.from(c.data, 'hex'));
    const r: any = { Read: 0, Encoded: '', Size: 0 };
    r.DecodeError = text(() => { const d = g['decode' + c.format](data); r.Value = d.value; r.Read = d.offset; });
    if (r.Value === undefined) { r.Value = c.value; }
    r.EncodeError = text(() => { r.Encoded = Buffer.from(g['encode' + c.format](r.Value)).toString('hex'); });
    r.SizeError = text(() => { r.Size = g['encodedSize' + c.format](r.Value); });
    return r;
});
console.log(JSON.stringify(out, (_, v) => typeof v === 'bigint' ? Number(v) : v instanceof Uint8Array ? Array.from(v) : v));
"""


def run(cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, encoding="utf-8", **kw)
    if r.returncode != 0:
        sys.exit(f"{' '.join(map(str, cmd))} exited with {r.returncode}:\n{r.stderr[-4000:]}")
    return r


def fields_of(value):
    """値の field を 1 段にする。Go は腕の field を Variant の中に持つ。"""
    out = {}
    for k, v in (value or {}).items():
        out.update(fields_of(v) if k.split("_")[0] == "Variant" else {k: v})
    return out


def execute(lang, tool, source, cases, formats, may_skip):
    """cases を生成した code で読み書きした結果。may_skip は飛ばされてよい format。"""
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        gen = d / f"gen.{lang}"
        r = run([tool, "-i", source, "-o", gen] + (["--package", "main"] if lang == "go" else []))
        missing = [l for l in r.stderr.splitlines() if "skipped " in l and not any(f"skipped {n}:" in l for n in may_skip)]
        if missing:
            sys.exit("a format was not generated:\n" + r.stderr)
        payload = json.dumps(cases)
        if lang == "go":
            (d / "go.mod").write_text("module bitvalues\n\ngo 1.22\n")
            arms = "".join(f'\t\tcase "{n}":\n\t\t\tout = append(out, one(&{n}{{}}, data))\n' for n in formats)
            (d / "main.go").write_text(GO_MAIN.replace("@CASES@", arms))
            r = run(["go", "run", "."], cwd=d, input=payload)
        else:
            (d / "main.ts").write_text(TS_MAIN)
            r = run(["node", d / "main.ts"], cwd=d, input=payload)
        return json.loads(r.stdout)


def main():
    lang, tool, source = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]).resolve()
    if lang not in ("go", "ts"):
        sys.exit(f"unknown language {lang}")
    cases = make_cases()
    for c in cases:
        order, fields = FORMATS[c["format"]]
        c["value"] = unpack(order, fields, bytes.fromhex(c["data"]))
    cases += make_routed_cases()
    results = execute(lang, tool, source, cases, [*FORMATS, *ROUTED], ())
    if len(results) != len(cases):
        sys.exit(f"{len(cases)} inputs but {len(results)} results")
    failed = 0
    for c, r in zip(cases, results):
        problems = []
        if c["bad"]:
            # 名前の無い field の値は書く側が決めるので、断るのは読む側だけ
            named = any(e is not None and not n.startswith("_") for n, *_, e in FORMATS[c["format"]][1])
            for k in ("DecodeError", "EncodeError", "SizeError") if named else ("DecodeError",):
                if not r[k]:
                    problems.append(f"{k} is empty for a value that breaks an expected value")
        else:
            for k in ("DecodeError", "EncodeError", "SizeError"):
                if r[k]:
                    problems.append(f"{k}: {r[k]}")
            got = {k.lower().replace("_", ""): v for k, v in fields_of(r["Value"]).items()}
            want = {k.lower().replace("_", ""): v for k, v in c["value"].items() if not k.startswith("_")}
            if c["format"] in ROUTED:
                got = {k: v for k, v in got.items() if k in want}  # 通らない腕の field も 0 で出てくる
            if got != want:
                problems.append(f"value: got {got}, want {want}")
            n = len(c["data"]) // 2
            if (r["Read"], r["Size"], r["Encoded"]) != (n, n, c["data"]):
                problems.append(f"read {r['Read']}, size {r['Size']}, encoded {r['Encoded']}, want {n} bytes {c['data']}")
        if problems:
            failed += 1
            if failed <= 10:
                print(f"{c['format']} {c['data']}{' (bad)' if c['bad'] else ''}: " + "; ".join(problems))
    print(f"{len(cases) - failed}/{len(cases)} inputs passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
