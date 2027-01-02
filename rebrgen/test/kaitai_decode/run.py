#!/usr/bin/env python3
"""Checks the .ksy of nast2kaitai (src/core/nast/backends/kaitai) with the inputs of unictest (ADR 0078).

For each format of test/inputs.json and test/inputs_utf8.json: nast2kaitai writes a .ksy, ksc
makes Python, Ruby and Java from it, and all of them decode every input.

- Python: every value has to be the one that ebm2python reads, and an input that ebm2python
  refuses has to be refused.
- Ruby: the same result as Python. Most targets of ksc align to a byte outside of an `if`, as Ruby
  does, and only Python and Java align where they read, so Python alone does not show a wrong order.
- Java: javac has to take every file, and the result is the same as that of Python. Its integers have
  a width, those of Python and Ruby do not. An u64 from 2^63 on is negative in Java, which is not an error.

It only decodes, so its numbers are not those of unictest, which encodes again.

A .ksy cannot write every format. known.json has the formats that nast2kaitai refuses and why, and
the inputs on which the Ruby or the Java of ksc is wrong. Exit 1: a format refused that is not in known.json, a
format in it that is not refused any more (or for another reason), or any wrong result.

Usage (from rebrgen/; needs ksc 0.11, ruby, java, javac, and the Kaitai runtimes of Python, Ruby and Java, the
last one as $KAITAI_JAVA_RUNTIME, or /opt/kaitai/kaitai-struct-runtime.jar):

    python test/kaitai_decode/run.py [-j N] [--keep] [--update-known] [part of a source name ...]

nast2kaitai is taken from $NAST_BIN_DIR, or from src/core/nast/build/*/bin.
"""

import argparse
import collections
import concurrent.futures
import json
import os
import pathlib as pl
import re
import shutil
import subprocess as sp
import sys
import tempfile

HERE = pl.Path(__file__).resolve().parent
WORK_DIR = HERE.parent.parent
REPO = WORK_DIR.parent
KNOWN = HERE / "known.json"
EXE = ".exe" if os.name == "nt" else ""
YAML_TO_JSON = 'require "yaml"; require "json"; puts JSON.dump(ARGV.to_h { |f| [f, YAML.load(File.read(f))] })'


def call(cmd, timeout=300):
    return sp.run([str(c) for c in cmd], capture_output=True, text=True, timeout=timeout)


def find_nast2kaitai():
    name = "nast2kaitai" + EXE
    if "NAST_BIN_DIR" in os.environ:
        return pl.Path(os.environ["NAST_BIN_DIR"]).resolve() / name
    found = sorted((REPO / "src/core/nast/build").glob(f"*/bin/{name}"), key=lambda p: p.stat().st_mtime)
    if not found:
        sys.exit("nast2kaitai is not built")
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
    if not item.get("hex"):
        return str(path)
    out = tmp / f"input_{number}.bin"
    out.write_bytes(bytes.fromhex(re.sub(r"#[^\n]*|\s", "", path.read_text())))
    return str(out)


def same(java, python):
    """The values of the dumps are the same. Java has no unsigned integers, so the largest are negative. Its
    enums are null for a number without a name, as for a field that is not there: Decode.java writes "?"."""
    if java == "?":
        return python is None or isinstance(python, str)
    if isinstance(java, dict) and isinstance(python, dict):
        return java.keys() == python.keys() and all(same(v, python[k]) for k, v in java.items())
    if isinstance(java, list) and isinstance(python, list):
        return len(java) == len(python) and all(map(same, java, python))
    if isinstance(java, str) and isinstance(python, str) and java.startswith("-"):
        return java == python or int(java) + 2**64 == int(python)
    return java == python and type(java) is type(python)


def reason(text):
    """The first error without its place, which changes when the source is edited."""
    # a message is a line, `file:line:col:`, the line of the source and a mark; warnings look the same
    messages = [m[1] for m in re.finditer(r"^(.+)\n\S.*:\d+:\d+:$", text, re.M) if ": warning: " not in m[1]]
    first = messages[0] if messages else (text.strip().split("\n")[0] or "no output")
    first = re.sub(r"\bfield\d+\b", "field", first)  # the number of a field without a name
    return re.sub(r" \(at \d+:\d+\)", "", first)


def ksc_errors(report):
    """{file: first error} from --ksc-json-output"""
    out = {}
    for path, r in report.items():
        errors = list(r.get("errors", []))
        for lang in (r.get("output") or {}).values():
            for spec in [lang] if "errors" in lang else lang.values():
                errors += spec.get("errors", []) if isinstance(spec, dict) else []
        if errors:
            out[path] = f"{errors[0].get('path')}: {errors[0].get('message')}"
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("only", nargs="*")
    ap.add_argument("-j", type=int, default=min(os.cpu_count() or 1, 4))
    ap.add_argument("--keep", action="store_true", help="keep the .ksy and the generated code")
    ap.add_argument("--update-known", action="store_true", help="write known.json from this run")
    args = ap.parse_args()
    if args.only and args.update_known:
        sys.exit("--update-known needs every source")
    ksc = shutil.which("ksc") or shutil.which("kaitai-struct-compiler")
    jar = pl.Path(os.environ.get("KAITAI_JAVA_RUNTIME", "/opt/kaitai/kaitai-struct-runtime.jar"))
    if not ksc or not shutil.which("ruby") or not shutil.which("javac") or not jar.exists():
        sys.exit(f"ksc, ruby, javac and {jar} are needed")
    tmp = pl.Path(tempfile.mkdtemp(prefix="kaitai_decode_"))
    try:
        ok = run(args, ksc, jar, tmp)
    finally:
        if args.keep:
            print("kept", tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    sys.exit(0 if ok else 1)


def run(args, ksc, jar, tmp):
    nast2kaitai = find_nast2kaitai()
    known = json.loads(KNOWN.read_text()) if KNOWN.exists() else {"refused": {}, "ruby": {}, "java": {}, "not_compared": {}}
    formats = read_inputs(args.only)
    sources = sorted({s for s, _ in formats})
    ebm_dir = tmp / "ebm"
    ebm_dir.mkdir()
    module = {s: "ebm_" + re.sub(r"\W", "_", str(s.relative_to(REPO))) for s in sources}
    label = {k: f"{k[0].relative_to(REPO).as_posix()} {k[1]}" for k in formats}

    def ebm(source):
        base = ebm_dir / module[source]
        r = call([WORK_DIR / "tool" / ("ebmgen" + EXE), "-i", source, "-o", f"{base}.ebm"])
        if r.returncode:
            raise SystemExit(f"ebmgen cannot read {source}: {r.stderr[-500:]}")
        # the info has the names of the fields that the .bgn does not name (decode.py goes into them)
        r = call([WORK_DIR / "tool" / ("ebm2python" + EXE), "-i", f"{base}.ebm", "--test-info", f"{base}.info.json"])
        if r.returncode:
            return reason(r.stderr)
        base.with_suffix(".py").write_text(r.stdout)
        return None

    def generate(key):
        r = call([nast2kaitai, "-i", key[0], "--root", key[1]])
        if r.returncode or not r.stdout.strip():
            return None, reason(r.stderr)
        return r.stdout, re.search(r"^  id: (\w+)", r.stdout, re.M)[1]

    pool = concurrent.futures.ThreadPoolExecutor(args.j)
    ebm_error = pool.map(ebm, sources)
    made = dict(zip(formats, pool.map(generate, formats)))
    ebm_error = dict(zip(sources, ebm_error))

    # one call of ksc takes many files, but two of the same id need different directories
    rounds, place = [], {}
    for key, (text, name) in made.items():
        if text is None:
            continue
        k = next((i for i, r in enumerate(rounds) if name not in r), len(rounds))
        if k == len(rounds):
            rounds.append({})
            (tmp / f"k{k}").mkdir()
        path = tmp / f"k{k}" / f"{name}.ksy"
        path.write_text(text)
        rounds[k][name] = str(path)
        place[key] = (k, name)

    java_files = {}

    def compile_round(k):
        files, out = list(rounds[k].values()), tmp / f"k{k}"
        errors = {}
        for lang, where in (("python", out), ("ruby", out / "ruby"), ("java", out / "java")):
            r = call([ksc, "-t", lang, "--java-package", f"k{k}", "--outdir", where, "--ksc-json-output", *files])
            report = json.loads(r.stdout)
            errors |= ksc_errors(report)
            if lang == "java":
                for path, one in report.items():
                    for spec in (one.get("output") or {}).get("java", {}).values():
                        java_files[path] = next((where / f["fileName"] for f in spec.get("files") or []), None)
        return errors, json.loads(call(["ruby", "-e", YAML_TO_JSON, *files]).stdout)

    compiled = list(pool.map(compile_round, range(len(rounds))))

    refused, not_compared, wrong, jobs, number = {}, {}, [], {}, 0
    for key, items in formats.items():
        if key not in place:
            refused[label[key]] = made[key][1]
            continue
        k, name = place[key]
        path = rounds[k][name]
        errors, yaml = compiled[k]
        if path in errors:
            wrong.append(f"{label[key]}: ksc refuses the .ksy: {errors[path]}")
            continue
        if ebm_error[key[0]]:
            not_compared[label[key]] = ebm_error[key[0]]
            continue
        inputs = []
        for item in items:
            number += 1
            inputs.append({"name": item["name"], "file": input_file(item, tmp, number)})
        job = tmp / f"k{k}" / f"{name}.job"
        job.write_text(json.dumps({
            "ksy_dir": str(tmp / f"k{k}"), "ebm_dir": str(ebm_dir), "ebm_module": module[key[0]], "format": key[1], "id": name,
            "unnamed": json.loads((ebm_dir / f"{module[key[0]]}.info.json").read_text()).get("unnamed_fields", []),
            # the name of the format in the code of ebm2python (データ is u30c7u30fcu30bf, ADR 0044)
            "type_names": json.loads((ebm_dir / f"{module[key[0]]}.info.json").read_text()).get("type_names", {}),
            "class": "".join(w.capitalize() for w in name.split("_")), "types": dict(yaml[path].get("types") or {}, **{name: yaml[path]}), "inputs": inputs,
            # the state that the format reads before it sets it: ebm2python starts with zeros too
            "params": [{"bool": False, "bytes": ""}.get(p["type"], 0) for p in yaml[path].get("params") or []],
        }))
        jobs[key] = job

    def decode_python(key):
        r = call([sys.executable, HERE / "decode.py", jobs[key]])
        return [json.loads(line) for line in r.stdout.splitlines()], r.stderr

    def decode_ruby(paths):
        r = call(["ruby", HERE / "decode.rb", *paths])
        return [json.loads(line) for line in r.stdout.splitlines()], r.stderr

    def decode_java():
        """One JVM for all: its start and that of javac take longer than the work."""
        lines = []
        for number, (key, path) in enumerate(jobs.items()):
            k, name = place[key]
            job = json.loads(path.read_text())
            source = java_files[rounds[k][name]]
            lines.append(["job", str(number), str(source), f"k{k}.{source.stem}"])
            for t, body in job["types"].items():
                lines.append(["type", t, *[a["id"] for a in body.get("seq") or [] if "id" in a], *(body.get("instances") or {})])
            lines += [["param", "bool" if p is False else "bytes" if p == "" else "int"] for p in job["params"]]
            lines += [["input", i["name"], i["file"]] for i in job["inputs"]]
        (tmp / "java.txt").write_text("".join("\t".join(line) + "\n" for line in lines))
        (tmp / "classes").mkdir()
        r = call(["java", "-Xss8m", "-cp", jar, HERE / "Decode.java", tmp / "java.txt", tmp / "classes", max(1, args.j - 1)])
        rows = [json.loads(line) for line in r.stdout.splitlines()]
        keys = list(jobs)
        return {keys[int(r[1])]: r[2] for r in rows if r[0] == "compile"}, {(keys[int(r[0])], r[1]): r[2:] for r in rows if r[0] != "compile"}, r.stderr if r.returncode else ""

    java = pool.submit(decode_java)
    python = dict(zip(jobs, pool.map(decode_python, jobs)))
    # a process for the files of one round: two rounds have classes of the same name
    chunks = []
    for k in range(len(rounds)):
        of_round = [str(j) for key, j in jobs.items() if place[key][0] == k]
        step = max(1, len(of_round) // (4 * args.j) + 1)
        chunks += [of_round[i:i + step] for i in range(0, len(of_round), step)]
    ruby = {}
    for paths, (rows, err) in zip(chunks, pool.map(decode_ruby, chunks)):
        k = pl.Path(paths[0]).parent.name
        ruby |= {(k, r[0], r[1]): r[2:] for r in rows}
        if err:
            wrong.append(f"ruby: {err[-300:]}")

    java_refused, java, err = java.result()
    if err:
        wrong.append(f"java: {err[-600:]}")
    good = read = values = ruby_same = java_same = 0
    ruby_wrong, java_wrong = {}, {label[key]: f"javac: {error}" for key, error in java_refused.items()}
    for key, (rows, err) in python.items():
        if len(rows) != len(formats[key]):
            wrong.append(f"{label[key]}: stopped after {len(rows)} of {len(formats[key])} inputs: {err[-300:]}")
        for r in rows:
            at = f"{label[key]} {r['name']}"
            if (r["ebm"] is None) != (r["ksy"] is None) or r["wrong"]:
                wrong.append(f"{at}: ebm2python: {r['ebm'] or 'read'}, .ksy: {r['ksy'] or 'read'} {r['wrong']}")
                continue
            good += 1
            read += r["ksy"] is None
            values += r["values"]
            k, name = place[key]
            error, value = ruby.get((f"k{k}", name, r["name"]), ("no result", None))
            if (error is None) == (r["ksy"] is None) and value == r["dump"] and error != "no result":
                ruby_same += 1
            else:
                ruby_wrong[at] = error or "other values than in Python"
            if key in java_refused:
                continue
            error, value = java.get((key, r["name"]), ("no result", None))
            if (error is None) == (r["ksy"] is None) and error != "no result" and same(value, r["dump"]):
                java_same += 1
            else:
                java_wrong[at] = error or "other values than in Python"

    total = sum(len(i) for i in formats.values())
    count = collections.Counter({label[k]: len(i) for k, i in formats.items()})
    print(f"{good} of {total} inputs as expected in Python ({read} read, {good - read} rejected; {values} values compared with ebm2python)")
    print(f"{ruby_same} of these {good} the same in Ruby, {java_same} in Java")
    print(f"{sum(count[l] for l in refused)} inputs of formats that nast2kaitai refuses, {sum(count[l] for l in not_compared)} without an ebm2python to compare with")
    now = {"refused": refused, "ruby": ruby_wrong, "java": java_wrong, "not_compared": not_compared}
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
