#!/usr/bin/env python3
"""nast2go と ebm2go の差分試験。

    python src/core/nast/backends/go/ebm_diff/run.py [--work DIR] [--seed N] [--random N] [--only S] [FILE.bgn ...]

.bgn ごとに両方の生成器で Go を出し、両方に Decode / Append のある宣言を
diff.go の registry に並べて 1 つの実行ファイルに組み、同じ入力で比べる。
入力を省くと example/ と rebrgen/src/test/ の .bgn 全部。既存の .dat は
rebrgen/test/inputs.json から format ごとに種にする。

前提: nast2go (src/core/nast/build/fast/bin) と rebrgen/tool の ebmgen / ebm2go が
build 済みであること。WORK の既定は ignore/nast_ebm_diff (毎回作り直す)。

結果は WORK/results.jsonl (1 宣言 1 行) と、標準出力の要約。種は固定
(--seed、既定 1) なので、同じ木なら同じ結果になる。
"""
import argparse
import concurrent.futures
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[6]
HERE = pathlib.Path(__file__).resolve().parent
NAST2GO = ROOT / "src/core/nast/build/fast/bin/nast2go"
EBMGEN = ROOT / "rebrgen/tool/ebmgen"
EBM2GO = ROOT / "rebrgen/tool/ebm2go"
ENV = dict(os.environ, LD_LIBRARY_PATH=f"{ROOT / 'tool'}:{ROOT / 'rebrgen/tool'}")

DECODE = re.compile(r"^func \(\w+ \*(\w+)\) Decode\(\w+ \[\]byte\) \(\[\]byte, ?error\)", re.M)
APPEND = re.compile(r"^func \(\w+ \*(\w+)\) Append\(\w+ \[\]byte\) +\(\[\]byte, ?error\)", re.M)


def rel(f):
    try:
        return f.relative_to(ROOT)
    except ValueError:
        return f


def run(cmd, timeout=120, cwd=None):
    try:
        p = subprocess.run(cmd, env=ENV, cwd=cwd, capture_output=True, text=True, errors="replace", timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -1, "", "timeout"


def generate(i, src, work, ebmgen, ebm2go):
    """両方の Go を出す。どちらかが出せなければ理由を返す。"""
    n, e = work / f"n{i}", work / f"e{i}"
    n.mkdir(parents=True, exist_ok=True)
    e.mkdir(parents=True, exist_ok=True)
    rc, out, err = run([str(NAST2GO), f"--package=n{i}", "-i", str(src)])
    if rc != 0 or not out.strip():
        return f"nast2go: {err.strip()[:200]}"
    (n / "gen.go").write_text(out)
    ebm = work / f"e{i}.ebm"
    rc, _, err = run([str(ebmgen), "-i", str(src), "-o", str(ebm)])
    if rc != 0:
        return f"ebmgen: {err.strip().splitlines()[0][:200] if err.strip() else rc}"
    rc, out, err = run([str(ebm2go), f"--package=e{i}", "-i", str(ebm)])
    if rc != 0 or not out.strip():
        return f"ebm2go: {err.strip()[:200]}"
    (e / "gen.go").write_text(out)
    return None


def load_seeds():
    """inputs.json の .dat を (source の実パス, format) ごとに集める。"""
    seeds = {}
    rb = ROOT / "rebrgen"
    for name in ("inputs.json",):
        p = rb / "test" / name
        if not p.exists():
            continue
        for ent in json.loads(p.read_text()):
            if ent.get("failure_case"):
                continue
            src = pathlib.Path(ent["source"].replace("$WORK_DIR", str(rb))).resolve()
            dat = pathlib.Path(ent["binary"].replace("$WORK_DIR", str(rb)))
            if not dat.exists():
                continue
            text = dat.read_text(errors="replace") if ent.get("hex") else None
            if text is not None:
                hexs = "".join(line.split("#", 1)[0] for line in text.splitlines())
                hexs = re.sub(r"\s+", "", hexs)
                try:
                    data = bytes.fromhex(hexs)
                except ValueError:
                    continue
            else:
                data = dat.read_bytes()
            seeds.setdefault((str(src), ent["format_name"]), []).append(data)
    return seeds


INT_TOKEN = re.compile(r"(?:==|!=|<=|>=|<|>)\s*(0x[0-9A-Fa-f]+|\d+)\b|^\s*(?:const\s+)?\w+(?:\s+\w+)?\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*$", re.M)
STR_TOKEN = re.compile(r'(?:==|!=)\s*"((?:[^"\\]|\\.)*)"')


def dictionary(gen_go):
    """nast2go の出力から比べている定数を拾い、探索の辞書にする (magic や enum の値)。"""
    toks = []
    for line in gen_go.splitlines():
        if "errors.New" in line or "Errorf" in line:
            continue
        for m in STR_TOKEN.finditer(line):
            try:
                toks.append(m.group(1).encode("latin-1").decode("unicode_escape").encode("latin-1"))
            except (UnicodeDecodeError, UnicodeEncodeError):
                pass
        for m in INT_TOKEN.finditer(line):
            v = int(m.group(1) or m.group(2), 0)
            if v < 2 or v >= 1 << 64:
                continue
            w = next(n for n in (1, 2, 4, 8) if v < 1 << (8 * n))
            toks.append(v.to_bytes(w, "big"))
            if w > 1:
                toks.append(v.to_bytes(w, "little"))
    out = []
    for t in toks:
        if t and t not in out:
            out.append(t)
    return out[:96]


def go_bytes(b):
    return "[]byte(" + json.dumps(b.decode("latin-1")).replace("\\u00", "\\x") + ")"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", default=str(ROOT / "ignore/nast_ebm_diff"))
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--random", type=int, default=300)
    ap.add_argument("--only", default="")
    ap.add_argument("--gen", type=int, default=32, help="乱数で埋めた値を encode した入力の数 (片側ごと、0 で無し)")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--ebmgen", default=str(EBMGEN), help="ebmgen の実行 file")
    ap.add_argument("--ebm2go", default=str(EBM2GO), help="ebm2go の実行 file")
    ap.add_argument("--lib", default="", help="LD_LIBRARY_PATH の先頭に足す場所 (別に build した ebm 用)")
    ap.add_argument("files", nargs="*")
    args = ap.parse_args()
    if args.lib:
        ENV["LD_LIBRARY_PATH"] = args.lib + ":" + ENV["LD_LIBRARY_PATH"]

    files = [pathlib.Path(f).resolve() for f in args.files]
    if not files:
        files = sorted((ROOT / "example").rglob("*.bgn")) + sorted((ROOT / "rebrgen/src/test").glob("*.bgn"))
    work = pathlib.Path(args.work)
    if work.exists():
        # 前回の作業場所だけを消す (go.mod の module 名で見分ける)
        mod = work / "go.mod"
        if any(work.iterdir()) and not (mod.exists() and mod.read_text().startswith("module diff\n")):
            print(f"{work} exists and is not a work directory of this tool", file=sys.stderr)
            return 1
        shutil.rmtree(work)
    work.mkdir(parents=True)

    skipped = {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        futs = {ex.submit(generate, i, f, work, args.ebmgen, args.ebm2go): (i, f) for i, f in enumerate(files)}
        for fut in concurrent.futures.as_completed(futs):
            i, f = futs[fut]
            why = fut.result()
            if why:
                skipped[str(rel(f))] = why
    (work / "go.mod").write_text("module diff\n\ngo 1.21\n")

    # 組めない package を除く (どちらかの出力が compile できない file)。
    pkgs = {i: f for i, f in enumerate(files) if str(rel(f)) not in skipped}
    build_errors = {}
    while True:
        rc, out, err = run(["go", "build", *[f"./n{i}" for i in pkgs], *[f"./e{i}" for i in pkgs]], timeout=1800, cwd=work)
        bad = set(int(m.group(2)) for m in re.finditer(r"^# diff/([ne])(\d+)", err, re.M))
        if rc == 0 or not bad:
            break
        # package ごとの compile error を全部残す (理由の集計用)
        for m in re.finditer(r"^# diff/([ne]\d+)\n((?:(?!# ).*\n?)*)", err, re.M):
            build_errors[m.group(1)] = {"file": str(rel(pkgs[int(m.group(1)[1:])])), "errors": m.group(2).splitlines()}
        for i in bad:
            skipped[str(rel(pkgs[i]))] = "build: " + next(
                (l for l in err.splitlines() if re.match(rf"^\S*[ne]{i}/", l)), "failed")[:200]
            del pkgs[i]

    seeds = load_seeds()
    reg = ["package main", "", "import ("]
    reg += [f'\tn{i} "diff/n{i}"\n\te{i} "diff/e{i}"' for i in pkgs]
    reg += [")", "", "func init() {"]
    used = set()
    count = 0
    entries = []
    for i, f in pkgs.items():
        ntext = (work / f"n{i}/gen.go").read_text()
        etext = (work / f"e{i}/gen.go").read_text()
        common = (set(DECODE.findall(ntext)) & set(APPEND.findall(ntext)) &
                  set(DECODE.findall(etext)) & set(APPEND.findall(etext)))
        name = str(rel(f))
        if not common:
            skipped[name] = "no declaration that both generators emit"
            continue
        used.add(i)
        dic = ", ".join(go_bytes(b) for b in dictionary(ntext))
        for fmt in sorted(common):
            s = ", ".join(go_bytes(b) for b in seeds.get((str(f), fmt), []))
            reg.append(f'\tregistry = append(registry, entry{{File: "{name}", Format: "{fmt}", '
                       f'NewA: func() codec {{ return &n{i}.{fmt}{{}} }}, NewB: func() codec {{ return &e{i}.{fmt}{{}} }}, '
                       f'Seeds: [][]byte{{{s}}}, Dict: [][]byte{{{dic}}}}})')
            count += 1
            entries.append((name, fmt))
    reg.append("}")
    # 使わない import を外す
    reg = [l for l in reg if not re.match(r'^\t[ne](\d+) ', l) or int(re.match(r'^\t[ne](\d+)', l).group(1)) in used]
    (work / "registry.go").write_text("\n".join(reg) + "\n")
    shutil.copy(HERE / "diff.go", work / "diff.go")
    rc, out, err = run(["go", "build", "-o", "diffrun", "."], timeout=1800, cwd=work)
    if rc != 0:
        print(err[:4000], file=sys.stderr)
        return 1
    base = [str(work / "diffrun"), f"-seed={args.seed}", f"-random={args.random}", f"-gen={args.gen}"]
    if args.only:
        base.append(f"-only={args.only}")
    lines = []
    start = 0
    while True:
        # 生成された code が止まらない・落ちる宣言は abort として記録し、次から続ける。
        rc, out, err = run(base + [f"-start={start}"], timeout=3600)
        got = [json.loads(l) for l in out.splitlines() if l.strip()]
        lines += got
        if rc == 0:
            break
        m = re.search(r"^ABORT (\d+) (.*)$", err, re.M)
        if m:
            bad, why = int(m.group(1)), m.group(2)
        else:
            bad = got[-1]["index"] + 1 if got else start
            _, _, terr = run(base + [f"-entry={bad}", "-trace"], timeout=600)
            tr = [l for l in terr.splitlines() if l.startswith("TRACE ")]
            first = next((l for l in terr.splitlines() if l.startswith(("fatal error", "runtime:", "panic"))), "crashed")
            why = f"{first}: {tr[-1][6:] if tr else ''}"
        lines.append({"index": bad, "file": entries[bad][0], "format": entries[bad][1], "aborted": why[:400]})
        start = bad + 1
    out = "".join(json.dumps(l) + "\n" for l in lines)
    (work / "results.jsonl").write_text(out)
    (work / "skipped.json").write_text(json.dumps(skipped, indent=1, sort_keys=True))
    (work / "build_errors.json").write_text(json.dumps(build_errors, indent=1, sort_keys=True))

    summarize(lines, skipped, len(files), count)
    return 0


def summarize(results, skipped, nfiles, ndecls):
    keys = ["consumed_diff", "value_diff", "encode_diff", "read_diff", "read_self_nast", "read_self_ebm", "only_nast", "only_ebm", "panic_nast", "panic_ebm"]
    aborted = [r for r in results if r.get("aborted")]
    results = [r for r in results if not r.get("aborted")]
    print(f"files {nfiles}, skipped {len(skipped)}, declarations compared {len(results)} (registered {ndecls})")
    print(f"aborted (hang / memory / crash): {len(aborted)}")
    for r in aborted:
        print(f"  {r['file']}:{r['format']}  {r['aborted'][:300]}")
    low = [r for r in results if r["both_ok"] * 20 < r["inputs"]]
    print(f"effectively untested (both decode < 5% of inputs): {len(low)}")
    tot = {}
    for r in results:
        for k, o in (r.get("origins") or {}).items():
            t = tot.setdefault(k, [0, 0])
            t[0] += o["inputs"]
            t[1] += o["both_ok"]
    print("inputs by origin (inputs / both decoded): " + ", ".join(f"{k} {v[0]}/{v[1]}" for k, v in sorted(tot.items())))
    for k in keys:
        hit = [r for r in results if r[k]]
        print(f"{k}: {len(hit)} declarations")
        for r in hit[:50]:
            kind = k.removesuffix("_diff").replace("_", "-")
            ex = next((x for x in r.get("examples", []) if x.split()[0] == kind), "")
            print(f"  {r['file']}:{r['format']} {r[k]}/{r['inputs']}  {ex[:200]}")


if __name__ == "__main__":
    sys.exit(main())
