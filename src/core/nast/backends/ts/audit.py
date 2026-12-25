#!/usr/bin/env python3
"""nast2ts の出力の点検。生成から集計までをこれ 1 本で行う。

  python src/core/nast/backends/ts/audit.py [--bin src/core/nast/build/fast/bin] [--work /tmp/nast_ts_audit]

example/ と rebrgen/src/test/ の .bgn を nast2ts (number / --use-bigint) と nast2go で
生成し、次の 2 つを出す。

  values  .bgn に書かれた値と、綴られた値が一致するか。
          assert (エラーメッセージに残る原文の整数・文字・文字列リテラル、定数、enum の
          member の値が条件式に現れるか)、リテラルの field、固定長、定数と enum
          (nast2go の出力と比べる。印字は別の実装)。原文の値が条件式のどこかに現れるかを
          見るだけなので、小さい値はマスクなどと偶然一致して見逃すことがある。
  skips   飛ばした宣言の理由の集計。根 (自分の理由) と連鎖 (uses skipped / calls fn) に
          分け、連鎖は同じ file の中で根までたどる。--compare-go なら nast2go も
          生成できなかった宣言を除く。
"""
import argparse, collections, glob, json, os, re, subprocess, sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", "..", "..", ".."))


def generate(bin_dir, work):
    files = []
    for d in ("example", "rebrgen/src/test"):
        for dp, _, fs in os.walk(os.path.join(ROOT, d)):
            files += [os.path.join(dp, f) for f in fs if f.endswith(".bgn")]
    files.sort()
    for sub, tool, extra in (("number", "nast2ts", []), ("bigint", "nast2ts", ["--use-bigint"]), ("go", "nast2go", [])):
        out = os.path.join(work, sub)
        os.makedirs(out, exist_ok=True)
        for f in files:
            key = os.path.relpath(f, ROOT)[:-4].replace("/", "_")
            ext = ".go" if tool == "nast2go" else ".ts"
            with open(os.path.join(out, key + ext), "wb") as o, open(os.path.join(out, key + ".err"), "wb") as e:
                subprocess.run([os.path.join(bin_dir, tool), "-i", f] + extra, stdout=o, stderr=e, cwd=ROOT)
    return len(files)


def js_unescape(s):
    return json.loads('"' + s + '"')

def bgn_string_bytes(body):
    # .bgn string literal body (between quotes), escapes like \0 \n \x..
    out = []
    i = 0
    while i < len(body):
        c = body[i]
        if c == '\\' and i + 1 < len(body):
            n = body[i + 1]
            m = {'0': 0, 'n': 10, 'r': 13, 't': 9, '\\': 92, '"': 34, "'": 39, 'a': 7, 'b': 8, 'f': 12, 'v': 11}
            if n == 'x':
                out.append(int(body[i + 2:i + 4], 16)); i += 4; continue
            if n in m:
                out.append(m[n]); i += 2; continue
            out.append(ord(n)); i += 2; continue
        out.extend(c.encode('utf-8')); i += 1
    return tuple(out)

def parse_ts(text):
    consts, enums = {}, {}
    for m in re.finditer(r'^export const (\w+)(?:: \w+)? = (\d+)n?;', text, re.M):
        consts[m.group(1)] = int(m.group(2))
    for m in re.finditer(r'^export const (\w+) = \{\n((?:    \w+: \d+n?,\n)*)\} as const;', text, re.M):
        enums[m.group(1)] = {k: int(v) for k, v in re.findall(r'    (\w+): (\d+)n?,', m.group(2))}
    return consts, enums

def parse_go(text):
    consts, enums = {}, {}
    for m in re.finditer(r'^const (\w+) = (\d+)$', text, re.M):
        consts[m.group(1)] = int(m.group(2))
    for m in re.finditer(r'^const \(\n((?:\t\w+ \w+ = \d+\n)*)\)', text, re.M):
        for name, typ, v in re.findall(r'\t(\w+) (\w+) = (\d+)', m.group(1)):
            enums.setdefault(typ, []).append(int(v))
    return consts, enums

TOKEN = re.compile(r"""0x[0-9a-fA-F_]+|0b[01_]+|0o[0-7_]+|\d[\d_]*|'(?:\\.|[^'])'|"(?:\\.|[^"])*"|[A-Za-z_]\w*(?:\.[A-Za-z_]\w*)*""")

def src_values(src, consts, enums):
    vals, unknown = [], []
    for t in TOKEN.findall(src):
        if t[0].isdigit():
            t2 = t.replace('_', '')
            vals.append(int(t2, 0) if t2[:2] in ('0x', '0b', '0o') else int(t2))
        elif t[0] == "'":
            b = bgn_string_bytes(t[1:-1])
            vals.append(b[0] if len(b) == 1 else b)
        elif t[0] == '"':
            vals.append(bgn_string_bytes(t[1:-1]))
        else:
            parts = t.split('.')
            if t in consts:
                vals.append(consts[t])
            elif len(parts) == 2 and parts[0] in enums and parts[1] in enums[parts[0]]:
                vals.append(enums[parts[0]][parts[1]])
    return vals

def cond_values(cond, consts, enums):
    vals = set()
    for m in re.finditer(r'new Uint8Array\(\[([\d, ]*)\]\)', cond):
        vals.add(tuple(int(x) for x in m.group(1).split(',') if x.strip()))
    stripped = re.sub(r'new Uint8Array\(\[[\d, ]*\]\)', ' ', cond)
    stripped = re.sub(r'"(?:\\.|[^"])*"', ' ', stripped)
    for m in re.finditer(r'\b(\d+)n?\b', stripped):
        vals.add(int(m.group(1)))
    for m in re.finditer(r'\b([A-Za-z_]\w*)(?:\.(\w+))?', stripped):
        a, b = m.group(1), m.group(2)
        if b and a in enums and b in enums[a]:
            vals.add(enums[a][b])
        elif a in consts:
            vals.add(consts[a])
    return vals


def values(ts_dir, go_dir):
    report = {"assert": [0, []], "literal_field": [0, []], "length": [0, []], "const_vs_go": [0, []], "enum_vs_go": [0, []]}
    for ts in sorted(glob.glob(os.path.join(ts_dir, '*.ts'))):
        name = os.path.basename(ts)[:-3]
        text = open(ts).read()
        consts, enums = parse_ts(text)
        lines = text.split('\n')
        for i, line in enumerate(lines):
            m = re.match(r'\s*if \(!\((.*)\)\) \{$', line)
            if m and i + 1 < len(lines):
                t = re.search(r'Error\("(?:\\.|[^"])*", "assertion failed: ((?:\\.|[^"])*)"\);', lines[i + 1])
                if t:
                    src = js_unescape(t.group(1))
                    want = src_values(src, consts, enums)
                    have = cond_values(m.group(1), consts, enums)
                    report["assert"][0] += 1
                    missing = [w for w in want if w not in have]
                    if missing:
                        report["assert"][1].append((name, i + 1, src, m.group(1), missing))
            m = re.match(r'\s*if \(!sameBytes\(.*, new Uint8Array\(\[([\d, ]*)\]\)\)\) \{$', line)
            if m and i + 1 < len(lines):
                t = re.search(r'"expected ((?:\\.|[^"])*)"\);', lines[i + 1])
                if t:
                    src = js_unescape(t.group(1))
                    report["literal_field"][0] += 1
                    got = tuple(int(x) for x in m.group(1).split(',') if x.strip())
                    if src.startswith('"'):
                        want = bgn_string_bytes(src[1:-1])
                        if want != got:
                            report["literal_field"][1].append((name, i + 1, src, got))
            m = re.match(r'\s*if \(.*\.length !== (\d+)\) \{$', line)
            if m and i + 1 < len(lines):
                t = re.search(r'does not match (\d+)"\);', lines[i + 1])
                if t:
                    report["length"][0] += 1
                    if t.group(1) != m.group(1):
                        report["length"][1].append((name, i + 1, t.group(1), m.group(1)))
        go_path = os.path.join(go_dir, name + '.go')
        if os.path.exists(go_path):
            gc, ge = parse_go(open(go_path).read())
            for k, v in consts.items():
                if k in gc:
                    report["const_vs_go"][0] += 1
                    if gc[k] != v:
                        report["const_vs_go"][1].append((name, k, v, gc[k]))
            for k, mem in enums.items():
                if k in ge:
                    report["enum_vs_go"][0] += 1
                    if list(mem.values()) != ge[k]:
                        report["enum_vs_go"][1].append((name, k, list(mem.values()), ge[k]))

    for k, (n, bad) in report.items():
        print(f"{k}: checked {n}, mismatch {len(bad)}")
        for b in bad:
            print("  " + repr(b))


def category(reason):
    r = re.sub(r'^\d+:\d+: ', '', reason)
    r = re.sub(r'field \w+ is declared twice', 'field X is declared twice', r)
    r = re.sub(r'fn \w+ ', 'fn X ', r)
    r = re.sub(r'constant \w+', 'constant X', r)
    r = re.sub(r' \(\d+\)', '', r)
    return r[:110]


def skipped_decls(path, tool):
    decl = {}
    if not os.path.exists(path):
        return decl
    for l in open(path, errors="replace"):
        m = re.match(re.escape(tool) + r': skipped (?:constant )?(\S+?):? (.*)$', l.strip())
        if m:
            decl[m.group(1).rstrip(':')] = m.group(2)
    return decl


def norm_name(name):
    # nast2go は camel、nast2ts は PascalCase と綴りが違うので、大小と `_` を落として比べる
    return name.replace('_', '').lower()


def skips(ts_dir, go_dir, compare_go):
    roots, chain_roots = collections.Counter(), collections.Counter()
    n_root = n_chain = 0
    for f in sorted(glob.glob(os.path.join(ts_dir, '*.err'))):
        decl = skipped_decls(f, "nast2ts")
        go_decl = {norm_name(k) for k in skipped_decls(os.path.join(go_dir, os.path.basename(f)), "nast2go")} if compare_go else set()
        go_failed = compare_go and os.path.exists(os.path.join(go_dir, os.path.basename(f))) and \
            os.path.getsize(os.path.join(go_dir, os.path.basename(f)[:-4] + '.go')) == 0
        for name, reason in decl.items():
            if compare_go and (norm_name(name) in go_decl or go_failed):
                continue
            cur = reason
            seen = set()
            chained = False
            while True:
                m1 = re.match(r'uses skipped (\w+)$', cur)
                m2 = re.match(r'calls fn (\w+), which was skipped: (.*)$', cur)
                if m2:
                    chained = True
                    cur = m2.group(2)
                    break
                if m1 and m1.group(1) in decl and m1.group(1) not in seen:
                    chained = True
                    seen.add(m1.group(1))
                    cur = decl[m1.group(1)]
                    continue
                if m1:
                    chained = True
                    cur = 'uses ' + m1.group(1) + ' (root not in this file)'
                break
            if chained:
                n_chain += 1
                chain_roots[category(cur)] += 1
            else:
                n_root += 1
                roots[category(reason)] += 1
    print(f"declarations skipped: {n_root + n_chain} (root {n_root}, chain {n_chain})")
    print("## root reasons")
    for k, v in roots.most_common():
        print(f"{v:4d}  {k}")
    print("## chains, by the root they lead to")
    for k, v in chain_roots.most_common():
        print(f"{v:4d}  {k}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default=os.path.join(ROOT, "src/core/nast/build/fast/bin"))
    ap.add_argument("--work", default="/tmp/nast_ts_audit")
    ap.add_argument("--no-generate", action="store_true", help="work の下の出力をそのまま使う")
    ap.add_argument("--compare-go", action="store_true", help="skips で nast2go も飛ばした宣言を除く")
    args = ap.parse_args()
    if not args.no_generate:
        n = generate(args.bin, args.work)
        print(f"generated {n} files")
    for mode in ("number", "bigint"):
        print(f"\n# values ({mode})")
        values(os.path.join(args.work, mode), os.path.join(args.work, "go"))
    print("\n# skips (number)")
    skips(os.path.join(args.work, "number"), os.path.join(args.work, "go"), args.compare_go)


if __name__ == "__main__":
    main()
