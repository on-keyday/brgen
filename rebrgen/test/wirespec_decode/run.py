#!/usr/bin/env python3
"""Checks the .wspec of nast2wirespec (src/core/nast/backends/wirespec) with the inputs of unictest (ADR 0080).

For each format of test/inputs.json and test/inputs_utf8.json: nast2wirespec writes a .wspec, wirespec makes C from
it, and the C reads every input and writes it again (with UBSan). The bytes have to be those of the input, every
value has to be the one that ebm2python reads, and an input that ebm2python refuses has to be refused.

A .wspec cannot write every format. known.json has the formats that nast2wirespec refuses and why, and the right
inputs that the C refuses (an array of more elements than --max-len). Exit 1: a refusal that is not in known.json, one
in it that is gone or has another reason, or any wrong result.

Usage (from rebrgen/; needs wirespec 0.4.2, its runtime header in $WIRESPEC_RUNTIME or /opt/wirespec/runtime, and cc):

    python test/wirespec_decode/run.py [-j N] [--keep] [--update-known] [part of a source name ...]

--changed N also makes N inputs from each one by changing bytes. Where they differ, look at the .bgn first: in
ebm2python the sum of two u8 can be more than 255 (method_clash, XzBlockHeader, FailTwice), and everywhere else here
it cannot.

nast2wirespec is taken from $NAST_BIN_DIR, or from src/core/nast/build/*/bin.
"""

import argparse
import collections
import concurrent.futures
import json
import os
import pathlib as pl
import random
import re
import shutil
import subprocess as sp
import sys
import tempfile

import harness

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
REPO = WORK_DIR.parent
KNOWN = HERE / "known.json"
EXE = ".exe" if os.name == "nt" else ""
FLAGS = ["-O0", "-Wno-pointer-sign", "-fsanitize=undefined", "-fno-sanitize-recover=undefined"]


def call(cmd, timeout=300):
    return sp.run([str(c) for c in cmd], capture_output=True, text=True, timeout=timeout, errors="replace")


def find_nast2wirespec():
    name = "nast2wirespec" + EXE
    if "NAST_BIN_DIR" in os.environ:
        return pl.Path(os.environ["NAST_BIN_DIR"]).resolve() / name
    found = sorted((REPO / "src/core/nast/build").glob(f"*/bin/{name}"), key=lambda p: p.stat().st_mtime)
    if not found:
        sys.exit("nast2wirespec is not built")
    return found[-1]


def read_inputs(only):
    """{(source, format): [input]}"""
    out = collections.OrderedDict()
    for name in ("inputs.json", "inputs_utf8.json"):
        for item in json.loads((WORK_DIR / "test" / name).read_text()):
            source = pl.Path(item["source"].replace("$WORK_DIR", str(WORK_DIR))).resolve()
            if not only or any(o in str(source) for o in only):
                out.setdefault((source, item["format_name"]), []).append(item)
    return out


def input_file(item, tmp, number):
    path = pl.Path(item["binary"].replace("$WORK_DIR", str(WORK_DIR)))
    if not item.get("hex") and "seed" not in item:
        return str(path)
    out = tmp / f"input_{number}.bin"
    if "seed" in item:
        out.write_bytes(changed(pl.Path(input_file({k: v for k, v in item.items() if k != "seed"}, tmp, f"{number}_of")).read_bytes(), random.Random(item["name"])))
        return str(out)
    out.write_bytes(bytes.fromhex(re.sub(r"#[^\n]*|\s", "", path.read_text())))
    return str(out)


def changed(data, rand):
    """Input that nobody wrote: a few bytes changed, or an end cut off or added."""
    data = bytearray(data)
    for _ in range(rand.choice((1, 1, 2, 4))):
        what = rand.randrange(8)
        at = rand.randrange(min(len(data), rand.choice((8, 64, 4096)))) if data else 0
        if not data or what == 0:
            data += bytes(rand.randrange(256) for _ in range(rand.randrange(1, 9)))
        elif what == 1:
            del data[rand.randrange(len(data)):]
        elif what == 2:
            del data[at]
        elif what < 6:
            data[at] ^= 1 << rand.randrange(8)
        else:
            data[at] = rand.choice((0, 1, 2, 0x7F, 0x80, 0xFF, rand.randrange(256)))
    return bytes(data)


def reason(text):
    """The first error without its place, which changes when the source is edited."""
    messages = [m[1] for m in re.finditer(r"^(.+)\n\S.*:\d+:\d+:$", text, re.M) if ": warning: " not in m[1]]
    first = messages[0] if messages else (text.strip().split("\n")[0] or "no output")
    return re.sub(r" \(at \d+:\d+\)", "", re.sub(r"\bfield\d+\b", "field", first))


def results(text, count):
    """[(result, values or None)] of the output of the program of harness.py"""
    out = []
    for part in text.split("input\n")[1:]:
        lines = part.splitlines()
        values = []
        for line in lines:
            if line.startswith("v "):
                _, path, value = line.split(" ")
                values.append([path, int(value)])
        last = lines[-1] if lines and not lines[-1].startswith("v ") else "stopped"
        out.append((last, values if last.startswith(("same", "different", "serialize")) else None))
    return out + [("stopped", None)] * (count - len(out))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("only", nargs="*")
    ap.add_argument("-j", type=int, default=min(os.cpu_count() or 1, 4))
    ap.add_argument("--keep", action="store_true", help="keep the .wspec and the generated code")
    ap.add_argument("--update-known", action="store_true", help="write known.json from this run")
    ap.add_argument("--changed", type=int, default=0, metavar="N", help="also N inputs made from each one by changing bytes: the C and ebm2python have to agree")
    ap.add_argument("--first", type=int, default=0, metavar="N", help="with --changed: the number of the first one, for other inputs than those of the last run")
    ap.add_argument("--json", help="write a row for each input to this file")
    args = ap.parse_args()
    if args.only and args.update_known:
        sys.exit("--update-known needs every source")
    runtime = pl.Path(os.environ.get("WIRESPEC_RUNTIME", "/opt/wirespec/runtime"))
    if not shutil.which("wirespec") or not (runtime / "wirespec_runtime.h").exists():
        sys.exit(f"wirespec and {runtime}/wirespec_runtime.h are needed")
    tmp = pl.Path(tempfile.mkdtemp(prefix="wirespec_decode_"))
    try:
        ok = run(args, runtime, tmp)
    finally:
        if args.keep:
            print("kept", tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    sys.exit(0 if ok else 1)


def run(args, runtime, tmp):
    nast2wirespec = find_nast2wirespec()
    known = json.loads(KNOWN.read_text()) if KNOWN.exists() else {"refused": {}, "not_compared": {}, "not_read": {}}
    formats = read_inputs(args.only)
    for items in formats.values():
        items += [dict(i, name=f"{i['name']}~{n}", seed=n, failure_case=None) for i in items for n in range(args.first, args.first + args.changed)]
    label = {k: f"{k[0].relative_to(REPO).as_posix()} {k[1]}" for k in formats}
    ebm_dir = tmp / "ebm"
    ebm_dir.mkdir()
    module = {s: "ebm_" + re.sub(r"\W", "_", str(s.relative_to(REPO))) for s, _ in formats}

    def ebm(source):
        base = ebm_dir / module[source]
        r = call([WORK_DIR / "tool" / ("ebmgen" + EXE), "-i", source, "-o", f"{base}.ebm"])
        if r.returncode:
            raise SystemExit(f"ebmgen cannot read {source}: {r.stderr[-500:]}")
        r = call([WORK_DIR / "tool" / ("ebm2python" + EXE), "-i", f"{base}.ebm", "--test-info", f"{base}.info.json"])
        if r.returncode:
            return reason(r.stderr)
        try:
            compile(r.stdout, "", "exec")
        except SyntaxError as e:
            return f"ebm2python: {e.msg}"
        base.with_suffix(".py").write_text(r.stdout)
        return None

    def one(number, key):
        """("refused" or "wrong" or "ran", why or [(result, values)], files)"""
        out = tmp / f"f{number}"
        out.mkdir()
        r = call([nast2wirespec, "-i", key[0], "--root", key[1]])
        if r.returncode or not r.stdout.strip():
            return "refused", reason(r.stderr), []
        spec = out / "input.wspec"
        spec.write_text(r.stdout)
        q = call(["wirespec", "compile", spec, "-t", "c", "-o", out])
        if q.returncode:
            return "wrong", f"wirespec refuses the .wspec: {(q.stderr + q.stdout).strip()[:300]}", []
        header = next(out.glob("*.h"))
        packet = re.search(r"^# Packet (\w+) reads", r.stdout, re.M)[1]
        (out / "main.c").write_text(harness.program(header.stem, header.read_text(), packet, harness.names_in_bgn(r.stdout, header.stem)))
        q = call([os.environ.get("CC", "cc"), *FLAGS, "-I", out, "-I", runtime, "-o", out / "main", out / "main.c", header.with_suffix(".c")])
        if q.returncode:
            return "wrong", "the C does not compile: " + " / ".join([e for e in q.stderr.split("\n") if "error" in e][:2]), []
        files = [input_file(item, out, i) for i, item in enumerate(formats[key])]
        q = call([out / "main", *files])
        rows = results(q.stdout, len(files))
        return "ran", [(f"stopped: {q.stderr.strip()[:200]}" if r == "stopped" else r, v) for r, v in rows], files

    pool = concurrent.futures.ThreadPoolExecutor(args.j)
    made = dict(zip(formats, pool.map(one, range(len(formats)), formats)))
    ran = [k for k, m in made.items() if m[0] == "ran"]
    sources = sorted({k[0] for k in ran})
    ebm_error = dict(zip(sources, pool.map(ebm, sources)))

    def compare(key):
        if ebm_error[key[0]]:
            return None, ""
        info = json.loads((ebm_dir / f"{module[key[0]]}.info.json").read_text())
        job = tmp / f"{module[key[0]]}.{key[1]}.json"
        job.write_text(json.dumps({
            "ebm_dir": str(ebm_dir), "ebm_module": module[key[0]], "format": key[1], "unnamed": info.get("unnamed_fields", []),
            # the name of the format in the code of ebm2python (データ is u30c7u30fcu30bf, ADR 0044)
            "type_names": info.get("type_names", {}),
            "inputs": [{"file": f, "values": values} for f, (_, values) in zip(made[key][2], made[key][1])],
        }))
        r = call([sys.executable, HERE / "compare.py", job])
        return [json.loads(line) for line in r.stdout.splitlines()], r.stderr

    compared = dict(zip(ran, pool.map(compare, ran)))

    refused, not_compared, not_read, wrong, rows = {}, {}, {}, [], []
    read = rejected = values = unnamed = alone = 0
    for key, (state, got, _) in made.items():
        items = formats[key]
        if state == "refused":
            refused[label[key]] = got
        elif state == "wrong":
            wrong.append(f"{label[key]}: {got}")
        if state != "ran":
            rows += [dict(format=label[key], input=i["name"], verdict=state, why=got) for i in items]
            continue
        other, err = compared[key]
        if other is None:
            not_compared[label[key]] = ebm_error[key[0]]
            other = [{"ebm": "" if i["failure_case"] is None and g[0].startswith(("parse ", "left ")) or i["failure_case"] else None, "same": 0, "wrong": [], "unnamed": 0} for i, g in zip(items, got)]
        elif len(other) != len(items):
            wrong.append(f"{label[key]}: compare.py stopped: {err[-300:]}")
            continue
        for item, (result, _), o in zip(items, got, other):
            refuses = result.startswith(("parse ", "left "))
            why = ""
            if result != "same" and not refuses:
                why = result
            elif refuses and o["ebm"] is None and item["failure_case"] is None and ("CAPACITY" in result or not_read.get(f"{label[key]} {item['name'].split('~')[0]}") == result):
                rows.append(dict(format=label[key], input=item["name"], verdict="not read", why=result))
                continue
            elif refuses and o["ebm"] is None and item["failure_case"] is False:
                not_read[f"{label[key]} {item['name']}"] = result
                rows.append(dict(format=label[key], input=item["name"], verdict="not read", why=result))
                continue
            elif refuses != (o["ebm"] is not None):
                why = f"{result}, ebm2python: {o['ebm'] or 'read'}"
            elif item["failure_case"] not in (None, refuses):
                why = f"{result}, and failure_case is {item['failure_case']}"
            elif o["wrong"]:
                why = "; ".join(o["wrong"][:4])
            rows.append(dict(format=label[key], input=item["name"], verdict="wrong" if why else "pass", why=why))
            if why:
                wrong.append(f"{label[key]} {item['name']}: {why}")
                continue
            read += not refuses
            rejected += refuses
            alone += label[key] in not_compared
            values += o["same"]
            unnamed += o["unnamed"]

    if args.json:
        pl.Path(args.json).write_text(json.dumps(rows, indent=0))
    total = sum(len(i) for i in formats.values())
    print(f"{read + rejected} of {total} inputs as expected ({read} read and written again, {rejected} rejected)")
    print(f"{values} values the same as in ebm2python, {unnamed} fields without a name not compared, {alone} inputs without an ebm2python to compare with")
    print(f"{sum(r['verdict'] == 'refused' for r in rows)} inputs of {len(refused)} formats that nast2wirespec refuses, {len(not_read)} inputs that are right and that the C does not read")
    now = {"refused": refused, "not_compared": not_compared, "not_read": not_read}
    if args.update_known:
        KNOWN.write_text(json.dumps(now, indent=1, ensure_ascii=False, sort_keys=True) + "\n")
        known = now
    for what, got in now.items():
        had = {k: v for k, v in known.get(what, {}).items() if not args.only or any(k.startswith(l) for l in label.values())}
        for k in sorted(got.keys() | had.keys()):
            if got.get(k) != had.get(k):
                wrong.append(f"{what}: {k}: {got.get(k, 'no longer')} (known.json: {had.get(k, 'not there')})")
    for w in wrong:
        print("WRONG", w)
    print("ok" if not wrong else f"{len(wrong)} wrong")
    return not wrong


if __name__ == "__main__":
    main()
