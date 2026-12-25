#!/usr/bin/env python3
"""分岐の中の field の値の形を、nast2ts の生成した code で確かめる。

    python union_test.py ts <nast2ts> <unions.bgn>

各入力で、読んだ値、書き戻した byte 列、数えるだけの口の長さ。書く口は、条件の選ぶ腕と
違う値、在るはずの field の無い値、腕の幅に入らない整数を断ること。number / bigint の
どちらで生成しても、値の形 (どれが `$kind` か) は変わらない。
"""
import json
import pathlib
import subprocess
import sys
import tempfile

# (format, byte 列, 値)。bytes は {"hex": ...}、bigint で変わる整数は {"int": ...}
TS_VALUES = [
    ("Opt", "00", {"kind": 0, "$kind": "End"}),
    ("Opt", "02040102", {"kind": 2, "$kind": "Mss", "len": 4, "mss": 0x102}),
    ("Opt", "030002aabb", {"kind": 3, "$kind": "Wide", "len": 2, "data": {"hex": "aabb"}}),
    ("Opt", "0507", {"kind": 5, "$kind": "Default", "len": 7}),
    ("Opt", "08ffee", {"kind": 8, "$kind": "..", "rest": {"hex": "ffee"}}),
    ("Ws", "02aabb", {"flag": 0, "plen": 2, "$kind": None, "body": {"hex": "aabb"}}),
    ("Ws", "fe0001ccddaa", {"flag": 1, "plen": 126, "$kind": "126", "ext": 1, "key": {"hex": "ccdd"}, "body": {"hex": "aa"}}),
    ("Ws", "7f0000000000000001aa", {"flag": 0, "plen": 127, "$kind": "127", "ext": {"int": 1}, "body": {"hex": "aa"}}),
    ("Flat", "010001aa", {"t": 1, "len": 1, "data": {"hex": "aa"}}),
    ("Flat", "0001aa", {"t": 0, "len": 1, "data": {"hex": "aa"}}),
    ("FlatWide", "00ff", {"t": 0, "n": {"int": 255}}),
    ("FlatWide", "01fffe", {"t": 1, "n": {"int": -2}}),
    ("FlatWide", "020000000000000005", {"t": 2, "n": {"int": 5}}),
    ("Nested", "010000070009", {"a": 1, "b": 0, "c": 0, "$kind": "1", "$kind_b": "0", "p": 7, "$kind_c": "..", "u": 9}),
    ("Nested", "01020200070809", {"a": 1, "b": 2, "c": 2, "$kind": "1", "$kind_b": "1..=3", "q": 7, "$kind_c": "c > 1", "s": 8, "t": 9}),
    ("Nested", "010400000a", {"a": 1, "b": 4, "c": 0, "$kind": "1", "$kind_b": None, "$kind_c": "..", "u": 10}),
    ("Nested", "02010005000a", {"a": 2, "b": 1, "c": 0, "$kind": "2", "r": 5, "$kind_c": "..", "u": 10}),
    ("Nested", "030000000b", {"a": 3, "b": 0, "c": 0, "$kind": None, "$kind_c": "..", "u": 11}),
    ("Uses", "010a020403040304", {"w": {"flag": 0, "plen": 1, "$kind": None, "body": {"hex": "0a"}}, "o": {"kind": 2, "$kind": "Mss", "len": 4, "mss": 0x304}, "same": 0x304}),
]
# (format, 元の byte 列, 値の直し方 (JS)、error の一部)
TS_REFUSED = [
    ("Opt", "02040102", "v.$kind = 'Wide'", '$kind is "Wide", but the other fields select "Mss"'),
    ("Opt", "02040102", "v.kind = 0", '$kind is "Mss", but the other fields select "End"'),
    ("Opt", "02040102", "delete v.$kind", 'but the other fields select "Mss"'),
    ("Opt", "00", "v.kind = 9", "nine"),
    ("Ws", "02aabb", "v.plen = 126", '$kind is null, but the other fields select "126"'),
    ("Ws", "fe0001ccddaa", "delete v.key", "key is missing, but the other fields say that it is present"),
    ("Ws", "fe0001ccddaa", "v.flag = 0", "key is set, but the other fields say that it is absent"),
    ("Nested", "010000070009", "v.b = 1", '$kind_b is "0", but the other fields select "1..=3"'),
    ("Nested", "010000070009", "v.a = 2", '$kind is "1", but the other fields select "2"'),
    ("Uses", "010a020403040304", "delete v.same", "same is missing"),
    ("Flat", "0001aa", "v.len = 256; v.data = new Uint8Array(256)", "len does not fit in u8, its type in this case"),
    ("FlatWide", "00ff", "v.n = int(256)", "n does not fit in u8"),
    ("FlatWide", "00ff", "v.n = int(-1)", "n does not fit in u8"),
    ("FlatWide", "01fffe", "v.n = int(32768)", "n does not fit in i16"),
    ("FlatWide", "01fffe", "v.n = int(-32769)", "n does not fit in i16"),
]

TS_MAIN = """import * as gen from './gen.ts';
import { readFileSync } from 'node:fs';
type Any = any;
const input = JSON.parse(readFileSync(0, 'utf-8'));
const mod = gen as Any;
const hex = (b: Uint8Array) => Buffer.from(b).toString('hex');
const int = (n: number): Any => (input.bigint ? BigInt(n) : n);
const plain = (v: Any): Any => {
    if (typeof v === 'bigint') { return { int: Number(v) }; }
    if (v instanceof Uint8Array) { return { hex: hex(v) }; }
    if (v && typeof v === 'object') { return Object.fromEntries(Object.entries(v).map(([k, x]) => [k, plain(x)])); }
    return v;
};
const message = (f: () => unknown) => {
    try { f(); return ''; }
    catch (e) { return String(e); }
};
const out = { values: [] as Any[], refused: [] as Any[] };
for (const [name, data] of input.values) {
    const v = mod[`decode${name}Exact`](Buffer.from(data, 'hex'));
    out.values.push([plain(v), hex(mod[`encode${name}`](v)), mod[`encodedSize${name}`](v)]);
}
for (const [name, data, change] of input.refused) {
    const v = mod[`decode${name}Exact`](Buffer.from(data, 'hex'));
    new Function('v', 'int', change)(v, int);
    out.refused.push([message(() => mod[`encode${name}`](v)), message(() => mod[`encodedSize${name}`](v))]);
}
console.log(JSON.stringify(out));
"""


def matches(want, got, big):
    """{"int": n} は、bigint で生成した時だけ bigint。"""
    if isinstance(want, dict) and set(want) == {"int"}:
        return got == (want if big else want["int"])
    if isinstance(want, dict) and isinstance(got, dict):
        return want.keys() == got.keys() and all(matches(want[k], got[k], big) for k in want)
    return want == got


def check_ts(tool, source, big):
    problems = []
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / "gen.ts")] + (["--use-bigint"] if big else []), capture_output=True, text=True, encoding="utf-8")
        if r.returncode or "skipped " in r.stderr:
            return ["a format was not generated:\n" + r.stderr]
        (d / "main.ts").write_text(TS_MAIN, encoding="utf-8")
        payload = json.dumps({"bigint": big, "values": [v[:2] for v in TS_VALUES], "refused": [r[:3] for r in TS_REFUSED]})
        r = subprocess.run(["node", str(d / "main.ts")], input=payload, capture_output=True, text=True, encoding="utf-8")
        if r.returncode:
            return [r.stderr]
    out = json.loads(r.stdout)
    for (name, data, want), (value, encoded, size) in zip(TS_VALUES, out["values"], strict=True):
        if not matches(want, value, big):
            problems.append(f"{name} {data}: value {value}, want {want}")
        if encoded != data or size * 2 != len(data):
            problems.append(f"{name} {data}: encoded {encoded}, size {size}")
    for (name, data, change, want), errors in zip(TS_REFUSED, out["refused"], strict=True):
        for what, got in zip(("encode", "encodedSize"), errors, strict=True):
            if want not in got:
                problems.append(f"{what} of {name} {data} with {change}: {got or 'accepted'}, want {want}")
    return problems


def main():
    lang = sys.argv[1]
    tool, source = (pathlib.Path(p).resolve() for p in sys.argv[2:4])
    if lang != "ts":
        sys.exit(f"unknown language {lang}")
    problems = check_ts(tool, source, False) + ["bigint: " + p for p in check_ts(tool, source, True)]
    for p in problems:
        print(p)
    print(f"{lang}: {len(TS_VALUES)} values, {len(TS_REFUSED)} refused values, {len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
