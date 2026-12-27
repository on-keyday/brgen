#!/usr/bin/env python3
"""生成物に、開発側の言葉が混ざらないこと。

    python comments_test.py <nast2go か nast2ts> <repo の root>

生成物は利用者が読む。日本語、ADR の番号、AST の node の名前 (BitCast など) が、入力の
.bgn に無いのに出てきたら失敗。手元の .bgn を全部、生成物の形が変わる option ごとに見る。Go は言語内テストの file も。
"""
import concurrent.futures
import pathlib
import re
import subprocess
import sys
import tempfile

JAPANESE = re.compile(r"[\u3000-\u30ff\u3400-\u9fff\uff00-\uffef]")
ADR = re.compile(r"\bADR\b")
INPUTS = ["example", "rebrgen/src/test", "rebrgen/test", "src/core/nast/testdata"]


def main():
    tool, root = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve()
    go = tool.stem == "nast2go"
    # 2 語以上の名前だけ。Field や Call は普通の語でもある
    nodes = set(re.findall(r'return "([A-Z][a-z]+(?:[A-Z][a-z]+)+)";', (root / "src/core/nast/node/nodes.h").read_text(encoding="utf-8")))
    if "BitCast" not in nodes:
        sys.exit("the names of the nodes were not found")
    sources = sorted(f for d in INPUTS for f in (root / d).glob("**/*.bgn"))
    if len(sources) < 100:
        sys.exit(f"only {len(sources)} inputs")

    def look(job):
        source, options = job
        given = source.read_text(encoding="utf-8", errors="replace")
        with tempfile.TemporaryDirectory() as tmp:
            test_file = pathlib.Path(tmp) / "test_file"
            test_file.write_text("", encoding="utf-8")
            r = subprocess.run([str(tool), "-i", str(source), *options, *(["--test-output", str(test_file)] if go else [])], capture_output=True, text=True, encoding="utf-8", errors="replace")
            text = r.stdout + test_file.read_text(encoding="utf-8")
        words = [p for p in (JAPANESE, ADR) if not p.search(given)]
        out = {f"{source.name} {options}: {line.strip()}" for line in text.split("\n") for p in words if p.search(line)}
        for line in text.split("\n"):
            comment = line.partition("//")[2]
            out |= {f"{source.name} {options}: {line.strip()}" for n in re.findall(r"\b[A-Z][a-z]+(?:[A-Z][a-z]+)+\b", comment) if n in nodes and n not in given}
        return r.returncode == 0, out

    jobs = [(s, o) for s in sources for o in ([], ["--union", "noheap"] if go else ["--use-bigint"])]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        results = list(pool.map(look, jobs))
    if sum(ok for ok, _ in results) < len(jobs) // 2:
        sys.exit(f"only {sum(ok for ok, _ in results)} of {len(jobs)} were generated")
    problems = sorted(set().union(*(p for _, p in results)))
    if problems:
        sys.exit("\n".join(problems[:40]))


main()
