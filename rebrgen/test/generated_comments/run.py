#!/usr/bin/env python3
"""Checks that the comments of the generated code are for its reader.

A comment of the generated code tells the reader what they need to use it (what an
offset means, when it fails, which version it needs, ...). This generates every .bgn
of example/ with every ebm2* and fails if a comment has words of the generator or of
its development, Japanese, or a config of the .bgn other than its source
(config.url, config.rfc).

Usage (from rebrgen/, after the tools are built into tool/):

    python test/generated_comments/run.py [--lang go --lang c ...] [--parallel 4]
"""

import argparse
import concurrent.futures as cf
import os
import pathlib as pl
import re
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
EXAMPLE = WORK_DIR.parent / "example"

# the comment syntax of each output: line comment markers, and whether /* */ is a comment
HASH = {"python", "ruby", "z3", "nim", "julia", "elixir"}
LINE_COMMENT = {"lua": ["--"], "ada": ["--"], "llvm": [";"]}
BLOCK = {"ocaml": ("(*", "*)")}  # the others: /* */

FORBIDDEN = [
    (re.compile(r"[\u3040-\u30ff\u3400-\u9fff\uff00-\uffef]"), "Japanese"),
    (re.compile(r"skipped in free function generation"), "a step of the generator"),
    (re.compile(r"init check \("), "a step of the generator"),
    (re.compile(r"\bno-op\b"), "a step of the generator"),
    (re.compile(r"ebm2wuffs_"), "a name of the generator"),
    (re.compile(r"\bTODO\b|\bFIXME\b|\bXXX\b"), "a mark of development"),
    (re.compile(r"not implemented", re.I), "a mark of development"),
    (re.compile(r"work in progress", re.I), "a mark of development"),
    (re.compile(r"\bADR[- ]?\d+"), "an ADR number"),
    (re.compile(r"\bconfig\.(?!url\b|rfc\b)[A-Za-z_][\w.]*\("), "a config for the generators"),
]

STRING = re.compile(r'"(?:[^"\\\n]|\\.)*"')


def comments(lang, text):
    """The text of each comment of the output (whole line, trailing, or in a block)."""
    markers = ["#"] if lang in HASH else LINE_COMMENT.get(lang, ["//"])
    block = lang not in HASH and lang not in LINE_COMMENT
    begin, finish = BLOCK.get(lang, ("/*", "*/"))
    if lang in BLOCK:
        markers = []
    in_block = False
    for line in text.split("\n"):
        if in_block:
            end = line.find(finish)
            yield line if end < 0 else line[:end]
            if end < 0:
                continue
            in_block = False
            line = line[end + 2:]
        code = STRING.sub('""', line)
        if block and begin in code:
            start = code.find(begin)
            end = code.find(finish, start + 2)
            yield code[start + 2:end] if end >= 0 else code[start + 2:]
            in_block = end < 0
            code = code[:start]
        for m in markers:
            pos = code.find(m)
            if pos >= 0:
                yield code[pos + len(m):]
                break


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lang", action="append", help="ebm2<lang> to check (default: all of src/ebmcg)")
    ap.add_argument("--parallel", type=int, default=4)
    args = ap.parse_args()
    langs = args.lang or sorted(d.name[4:] for d in (WORK_DIR / "src" / "ebmcg").iterdir() if d.name.startswith("ebm2"))
    env = dict(os.environ, LD_LIBRARY_PATH="/opt/futils/lib:" + str(WORK_DIR / "tool") + ":" + os.environ.get("LD_LIBRARY_PATH", ""))
    sources = sorted(EXAMPLE.rglob("*.bgn"))
    errors = []
    with tempfile.TemporaryDirectory() as tmp:
        def to_ebm(src):
            out = pl.Path(tmp) / (str(src.relative_to(EXAMPLE)).replace("/", "__") + ".ebm")
            r = sp.run([str(WORK_DIR / "tool" / "ebmgen"), "-i", str(src), "-o", str(out)], env=env, capture_output=True)
            return (src, out) if r.returncode == 0 and out.exists() else None

        def check(job):
            lang, (src, ebm) = job
            r = sp.run([str(WORK_DIR / "tool" / ("ebm2" + lang)), "-i", str(ebm)], env=env, capture_output=True)
            if r.returncode != 0:
                return []
            found = []
            for c in comments(lang, r.stdout.decode("utf-8", "replace")):
                for pat, why in FORBIDDEN:
                    if pat.search(c):
                        found.append(f"{lang} {src.relative_to(EXAMPLE)}: {why}: {c.strip()[:120]}")
            return found

        with cf.ThreadPoolExecutor(args.parallel) as ex:
            ebms = [e for e in ex.map(to_ebm, sources) if e]
            for found in ex.map(check, [(l, e) for l in langs for e in ebms]):
                errors.extend(found)
    # every language and kind, so that one with many does not hide the others
    shown = {}
    for e in errors:
        lang, _, rest = e.partition(" ")
        shown.setdefault((lang, rest.split(": ")[1]), []).append(e)
    for (lang, why), found in shown.items():
        print(f"{lang}: {why}: {len(found)} comments")
        for text in list(dict.fromkeys(found))[:5]:
            print("    " + text)
    print(f"{len(ebms)} .bgn, {len(langs)} languages: {len(errors)} comments to fix")
    if not ebms:
        print("ebmgen converted no .bgn: nothing was checked")
    return 1 if errors or not ebms else 0


if __name__ == "__main__":
    sys.exit(main())
