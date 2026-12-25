#!/usr/bin/env python3
"""nast2ts の encode と encodedSize が、固定長の配列に短い / 長い配列を渡すと断ること。

    python array_length_test.py <nast2ts> <array_length.bgn>

TS の配列は長さを型に持たないので、確かめないと足りない要素を 0 で書き、余りを捨てる。
(Go は [N]T なので起きない)
"""
import pathlib
import subprocess
import sys
import tempfile

MAIN = """import { decodeLen, encodeLen, encodedSizeLen } from './gen.ts';
type Any = any;
const ok = (): Any => ({
    a: [1, 2, 3], b: new Uint8Array([1, 2, 3]), c: [{ v: 1 }, { v: 2 }],
    d: [new Uint8Array([1, 2]), new Uint8Array([3, 4])], e: [1, 1], f: [1, 2], g: [7, 7],
    h: [[[1, 2], [3, 4]], [[5, 6], [7, 8]]], i: [1, 0, 1, 0, 1, 0], j: [1, 0], n: 2, k: [1, 2],
});
// 配列を 1 要素だけ短く / 長くする。path は入れ子の添字。
const resize = (v: Any, path: (string | number)[], longer: boolean) => {
    const last = path[path.length - 1];
    const owner = path.slice(0, -1).reduce((o, k) => o[k], v);
    const s = owner[last];
    const items = longer ? [...s, s[0]] : [...s].slice(0, -1);
    owner[last] = s instanceof Uint8Array ? new Uint8Array(items) : items;
};
const bad: string[] = [];
const refused = (what: string, f: () => unknown) => {
    try { f(); bad.push(`${what}: accepted`); }
    catch (e) { if (!/length of|must have \\d+ elements/.test(String(e))) { bad.push(`${what}: refused for another reason: ${e}`); } }
};
const data = encodeLen(ok());
if (encodedSizeLen(ok()) !== data.length) { bad.push('encodedSize disagrees with encode'); }
if (Buffer.compare(encodeLen(decodeLen(data).value), data) !== 0) { bad.push('round trip changed the bytes'); }
const paths = ['a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k'].map((k) => [k] as (string | number)[]);
paths.push(['d', 1], ['h', 1], ['h', 1, 0]);
for (const path of paths) {
    for (const longer of [false, true]) {
        const v = ok();
        resize(v, path, longer);
        const what = `${path.join('.')} ${longer ? 'long' : 'short'}`;
        refused(`encode ${what}`, () => encodeLen(v));
        refused(`encodedSize ${what}`, () => encodedSizeLen(v));
    }
}
console.log(bad.join('\\n') || `${paths.length * 4} wrong lengths refused`);
process.exitCode = bad.length ? 1 : 0;
"""


def main():
    tool, source = (pathlib.Path(p).resolve() for p in sys.argv[1:3])
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        r = subprocess.run([str(tool), "-i", str(source), "-o", str(d / "gen.ts")], capture_output=True, text=True, encoding="utf-8")
        if r.returncode != 0 or "skipped " in r.stderr:
            sys.exit("a format was not generated:\n" + r.stderr)
        (d / "main.ts").write_text(MAIN, encoding="utf-8")
        r = subprocess.run(["node", str(d / "main.ts")], capture_output=True, text=True, encoding="utf-8")
        print(r.stdout + r.stderr)
        sys.exit(1 if r.returncode else 0)


if __name__ == "__main__":
    main()
