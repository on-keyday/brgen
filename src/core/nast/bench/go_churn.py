#!/usr/bin/env python3
"""入力の .bgn を少し変えたとき、生成した code が何行変わるかを nast2go / nast2ts / ebm2go で比べる。

    python src/core/nast/bench/go_churn.py [--nast-bin DIR] [--ebm-bin DIR] [--src2json PATH]
                                           [--renumber] [--keep DIR] [--json FILE]

example/ の 5 本 (INPUTS) のそれぞれに、次の 5 種の変更を 1 つずつ入れる。

  field     対象の format の、目印の行の直後に field を 1 つ足す
  rename    目印の行の field の名前を変える (対象の format の中の参照も)
  delete    目印の行の field を消す
  comment   対象の format の直前に comment を 1 行足す (意味は変わらない)
  format    対象の format の直前に、誰も使わない format を 1 つ足す

変更は file の途中に入れる。末尾に足すと、後ろの番号がずれる影響が見えない。

列の意味:
  lines    変更前の出力の行数
  diff     変わった行数 (git diff --numstat の足した行 + 消した行)
  hunks    変わった場所の数 (文脈 0 行)
  renamed  diff のうち、識別子の中の数字 (型の幅は除く) を潰すと同じになる行
           (番号のずれだけで変わった行)

--renumber は試算: 出力の局所変数の番号を、関数ごとに現れた順の 1, 2, 3 ... に振り直してから
比べる (生成器がそう振った場合に diff が何行になるか)。code の意味は変えず、比較にだけ使う。

nast2go と nast2ts は .bgn を直に読む。nast2ts は分岐の中に field のある format をまだ
出せないので、飛ばした format の数 (skipped formats) も見ること。ebm2go は src2json -> ebmgen -> ebm2go と通す。
どれかが失敗したら、その理由を出して終了コード 1 で終わる (数字を黙って欠かさない)。
"""
import argparse
import collections
import json
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[4]
EXE = ".exe" if sys.platform == "win32" else ""

# (入力, 対象の format の行, field を足す目印の行)。目印は対象の format の中で最初に現れる行。
# どちらの道具も全部の format を出せる入力から、大きさを散らして選んだ (行数は .bgn)。
INPUTS = [
    ("udp.bgn", "format UDPHeader:", "    src_port :u16"),                          # 13
    ("png.bgn", "format pHYs:", "    pixels_per_unit_x :u32"),                      # 106
    ("icmp.bgn", "format PrefixInformation:", "    prefix_length: u8"),             # 350
    ("ospfv3.bgn", "format RouterInformationCapabilities:", "    reserved :u26"),   # 391
    ("tpm2.bgn", "format TPM2Load:", "    parentHandle :u32"),                      # 928
]

KINDS = ("field", "rename", "delete", "comment", "format")


def run(cmd, **kw):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, **kw)
    if r.returncode != 0:
        raise RuntimeError(f"{' '.join(map(str, cmd))} exited with {r.returncode}: "
                           + r.stderr.decode("utf-8", "replace")[-2000:])
    return r


def copy_imports(name: str, dst: pathlib.Path):
    """config.import で読む file を、元と同じ相対の位置に写す。"""
    seen, work = {name}, [name]
    while work:
        cur = work.pop()
        text = (ROOT / "example" / cur).read_text(encoding="utf-8")
        for m in re.finditer(r'config\.import\("([^"]+)"\)', text):
            rel = (pathlib.PurePosixPath(cur).parent / m.group(1)).as_posix()
            if rel in seen:
                continue
            seen.add(rel)
            work.append(rel)
            (dst / rel).parent.mkdir(parents=True, exist_ok=True)
            (dst / rel).write_bytes((ROOT / "example" / rel).read_bytes())


def insert(text: str, target: str, marker: str, kind: str) -> str:
    lines = text.split("\n")
    at = next((i for i, l in enumerate(lines) if l.rstrip() == target), None)
    if at is None:
        raise RuntimeError(f"target format not found: {target!r}")
    if kind in ("field", "rename", "delete"):
        m = next((i for i in range(at + 1, len(lines)) if lines[i].rstrip() == marker), None)
        if m is None:
            raise RuntimeError(f"marker line not found: {marker!r}")
        indent = marker[: len(marker) - len(marker.lstrip())]
        name = marker.split(":")[0].strip()
        if kind == "field":
            lines.insert(m + 1, f"{indent}churn_added :u8")
        elif kind == "delete":
            del lines[m]
        else:
            end = next((i for i in range(at + 1, len(lines)) if lines[i][:1] not in ("", " ", "\t", "#")), len(lines))
            for i in range(at + 1, end):
                lines[i] = re.sub(rf"\b{re.escape(name)}\b", "churn_renamed", lines[i])
    elif kind == "comment":
        lines.insert(at, "# churn: a comment that means nothing")
    elif kind == "format":
        lines[at:at] = ["format ChurnAdded:", "    churn_a :u8", "    churn_b :u16", ""]
    return "\n".join(lines)


def renumber(text: str) -> str:
    """局所変数の番号を、関数ごとに現れた順に振り直す。"""
    ident = re.compile(r"\b(?!u?int\d|float\d)([a-z][A-Za-z_]*?)(\d+)(_?)\b")
    out, seen = [], {}
    for line in text.split("\n"):
        if line.startswith(("func ", "function ", "export function ")):
            seen = {}
        out.append(ident.sub(lambda m: f"{m[1]}{seen.setdefault(m[2], len(seen) + 1)}{m[3]}", line))
    return "\n".join(out)


def diff(before: pathlib.Path, after: pathlib.Path):
    r = subprocess.run(["git", "diff", "--no-index", "--no-color", "--no-ext-diff", "-U0", str(before), str(after)],
                       capture_output=True)
    if r.returncode not in (0, 1):
        raise RuntimeError("git diff failed: " + r.stderr.decode("utf-8", "replace"))
    minus, plus, hunks = [], [], 0
    in_hunk = False
    for l in r.stdout.decode("utf-8", "replace").split("\n"):
        if l.startswith("@@"):
            hunks += 1
            in_hunk = True
        elif in_hunk and l.startswith("-"):
            minus.append(l[1:])
        elif in_hunk and l.startswith("+"):
            plus.append(l[1:])
    def blur(ls):
        # uint8 と uint16 のような型の違いは番号のずれではないので潰さない
        return collections.Counter(re.sub(r"(?<=[A-Za-z_])(?<!int)(?<!float)\d+", "#", l) for l in ls)
    same = sum((blur(minus) & blur(plus)).values())
    return {"diff": len(minus) + len(plus), "hunks": hunks, "renamed": 2 * same}


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser()
    ap.add_argument("--nast-bin", type=pathlib.Path, default=ROOT / "src/core/nast/build/fast/bin")
    ap.add_argument("--ebm-bin", type=pathlib.Path, default=ROOT / "rebrgen/tool")
    ap.add_argument("--src2json", type=pathlib.Path, default=ROOT / "tool" / f"src2json{EXE}")
    ap.add_argument("--renumber", action="store_true", help="番号を関数ごとに振り直した場合の試算")
    ap.add_argument("--keep", type=pathlib.Path, help="入力と出力を残す場所")
    ap.add_argument("--json", type=pathlib.Path, help="結果を JSON で書く")
    args = ap.parse_args()

    def nast2go(src: pathlib.Path, out: pathlib.Path):
        r = run([args.nast_bin / f"nast2go{EXE}", "-i", src, "-o", out, "--package", "churn"])
        return r.stderr.decode("utf-8", "replace").count("skipped ")

    def nast2ts(src: pathlib.Path, out: pathlib.Path):
        r = run([args.nast_bin / f"nast2ts{EXE}", "-i", src, "-o", out])
        return r.stderr.decode("utf-8", "replace").count("skipped ")

    def ebm2go(src: pathlib.Path, out: pathlib.Path):
        ast, ebm = out.with_suffix(".json"), out.with_suffix(".ebm")
        ast.write_bytes(run([args.src2json, src]).stdout)
        run([args.ebm_bin / f"ebmgen{EXE}", "-i", ast, "-o", ebm])
        out.write_bytes(run([args.ebm_bin / f"ebm2go{EXE}", "-i", ebm]).stdout)
        return 0

    rows = []
    with tempfile.TemporaryDirectory() as tmp:
        base = args.keep or pathlib.Path(tmp)
        for name, target, marker in INPUTS:
            text = (ROOT / "example" / name).read_text(encoding="utf-8").replace("\r\n", "\n")
            for tool, gen in (("nast2go", nast2go), ("nast2ts", nast2ts), ("ebm2go", ebm2go)):
                outs = {}
                for kind in ("base", *KINDS):
                    # import を解けるよう、変えた入力は元と同じ名前で別の directory に置く
                    d = base / tool / name.removesuffix(".bgn") / kind
                    d.mkdir(parents=True, exist_ok=True)
                    copy_imports(name, d)
                    src = d / name
                    src.write_text(text if kind == "base" else insert(text, target, marker, kind), encoding="utf-8")
                    outs[kind] = d / ("gen.ts" if tool == "nast2ts" else "gen.go")
                    skipped = gen(src, outs[kind])
                    if args.renumber:
                        outs[kind].write_text(renumber(outs[kind].read_text(encoding="utf-8")), encoding="utf-8")
                    if kind == "base":
                        base_skipped = skipped
                lines = outs["base"].read_text(encoding="utf-8").count("\n")
                for kind in KINDS:
                    rows.append({"input": name, "tool": tool, "change": kind, "lines": lines,
                                 "skipped": base_skipped, **diff(outs["base"], outs[kind])})

    print(f"{'input':<16}{'tool':<9}{'change':<9}{'lines':>7}{'diff':>7}{'hunks':>7}{'renamed':>9}  skipped formats")
    for r in rows:
        print(f"{r['input']:<16}{r['tool']:<9}{r['change']:<9}{r['lines']:>7}{r['diff']:>7}{r['hunks']:>7}{r['renamed']:>9}"
              f"  {r['skipped'] or ''}")
    if args.json:
        args.json.write_text(json.dumps(rows, indent=1), encoding="utf-8")


if __name__ == "__main__":
    try:
        main()
    except RuntimeError as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)
