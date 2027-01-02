#!/usr/bin/env python3
"""Looks for a function that ebmgen takes for safe, and is not (ADR 0057): in the code of ebm2python, decodes the
inputs of the unictest and changed copies of them, and calls every function. A failure has to be a BgnError. An
IndexError, a division by zero or a missing field is a check that ebmgen left out by mistake.

Functions with arguments get random numbers and byte arrays. A negative index, which Python accepts, is a failure too.
Not in CI: what it finds depends on the time it gets.

Usage (from rebrgen/, after ebmgen and ebm2python are built into tool/):

    python test/function_checks/fuzz.py [-j 2] [-n 30] [--seed 1] [--sources websocket,tar]
"""

import argparse
import ast
import collections
import concurrent.futures
import inspect
import io
import json
import pathlib as pl
import random
import re
import resource
import signal
import subprocess as sp
import sys
import tempfile
import types

WORK_DIR = pl.Path(__file__).resolve().parent.parent.parent
BAD = (IndexError, ZeroDivisionError, AttributeError, TypeError, KeyError, NameError)


class Timeout(BaseException):
    pass


def alarm(*_):
    raise Timeout


class Subscripts(ast.NodeTransformer):
    def visit_Subscript(self, node):
        self.generic_visit(node)
        if isinstance(node.ctx, ast.Load) and not isinstance(node.slice, (ast.Slice, ast.Tuple)):
            return ast.copy_location(ast.Call(ast.Name("_fuzz_at", ast.Load()), [node.value, node.slice], []), node)
        return node

    # the types of the annotations stay
    def visit_arg(self, node):
        return node

    def visit_AnnAssign(self, node):
        node.value = self.visit(node.value) if node.value else None
        return node

    def visit_FunctionDef(self, node):
        if node.name.startswith("_bgn"):  # written by hand
            return node
        node.body = [self.visit(b) for b in node.body]
        return node


def at(base, index):
    if isinstance(index, int) and index < 0 and isinstance(base, (bytes, bytearray, list)):
        raise IndexError(f"negative index {index}")
    return base[index]


def load(source: str, options: list):
    with tempfile.TemporaryDirectory(prefix="function_checks_") as tmp:
        ebm = pl.Path(tmp) / "out.ebm"
        if sp.run([WORK_DIR / "tool" / "ebmgen", "-i", source, "-o", ebm, *options], capture_output=True).returncode != 0:
            return None
        code = sp.run([WORK_DIR / "tool" / "ebm2python", "-i", ebm], capture_output=True, text=True, encoding="utf-8")
        if code.returncode != 0:
            return None
    tree = ast.fix_missing_locations(Subscripts().visit(ast.parse(code.stdout)))
    module = types.ModuleType("generated_" + pl.Path(source).stem)
    sys.modules[module.__name__] = module
    module._fuzz_at = at
    exec(compile(tree, source + ".py", "exec"), module.__dict__)
    return module


def fixed_lengths(source: str) -> dict:
    """(function, place of the parameter) -> N of `[N]u8`: the function counts on that length"""
    lengths = {}
    for name, parameters in re.findall(r"^\s*fn (\w+)\((.*?)\)", pl.Path(source).read_text(encoding="utf-8"), re.M):
        for place, parameter in enumerate(parameters.split(",")):
            if fixed := re.search(r":\s*\[(\d+)\]", parameter):
                lengths[name, place] = int(fixed.group(1))
    return lengths


def argument(annotation: str, rng: random.Random, length: int | None = None):
    if annotation == "int":
        return rng.choice([0, 1, 2, 3, 4, 7, 8, 127, 128, 255, rng.randrange(256)])
    if annotation == "bool":
        return rng.random() < 0.5
    if annotation in ("bytes", "bytearray", "Union[bytes,bytearray]", "List[int]", "list[int]"):
        data = [rng.choice([0, 1, 48, 57, 97, 0xC3, 0xE2, 0xF0, 0x80, rng.randrange(256)]) for _ in range(rng.choice([0, 0, 1, 2, 3, 4, 9]) if length is None else length)]
        return data if "ist" in annotation else bytearray(data)
    return None


def text_of(annotation) -> str:
    return annotation.strip("'\"") if isinstance(annotation, str) else getattr(annotation, "__name__", str(annotation))


def one(source: str, items: list, count: int, seed: int, options: list):
    resource.setrlimit(resource.RLIMIT_AS, (2 << 30, 2 << 30))
    signal.signal(signal.SIGALRM, alarm)
    rng = random.Random(f"{seed}{pl.Path(source).name}")
    stats, found, lengths = collections.Counter(), {}, fixed_lengths(source)
    try:
        module = load(source, options)
    except SyntaxError as e:
        return source, stats, {("load", "SyntaxError", str(e)): ""}
    if module is None:
        return source, collections.Counter(refused=1), {}
    bgn_error = getattr(module, "BgnError", ())

    def call(name, f, what):
        signal.setitimer(signal.ITIMER_REAL, 1)
        try:
            result = f()
            signal.setitimer(signal.ITIMER_REAL, 0)
            stats["calls"] += 1
            return True, result
        except bgn_error:
            stats["refused inputs" if name.endswith(".decode") else "failures reported"] += 1
        except (Timeout, RecursionError, MemoryError):
            stats["given up"] += 1
        except BAD as e:
            line = e.__traceback__
            while line.tb_next:
                line = line.tb_next
            found.setdefault((name, type(e).__name__, str(e)[:120], line.tb_frame.f_code.co_name), what)
        except Exception as e:
            stats[f"other {type(e).__name__}"] += 1
        finally:
            signal.setitimer(signal.ITIMER_REAL, 0)
        return False, None

    def visit(obj, seen, what, depth=0):
        if id(obj) in seen or depth > 12 or len(seen) > 300:
            return
        seen.add(id(obj))
        if isinstance(obj, (list, tuple)):
            for child in obj[:20]:
                visit(child, seen, what, depth + 1)
            return
        if type(obj).__module__ != module.__name__ or not hasattr(type(obj), "decode"):
            return
        for child in list(vars(obj).values()):
            visit(child, seen, what, depth + 1)
        for name, f in vars(type(obj)).items():
            if name.startswith("__") or name in ("decode", "encode") or not inspect.isfunction(f):
                continue
            functions(f"{type(obj).__name__}.{name}", f, what, obj)

    def functions(name, f, what, *bound):
        parameters = list(inspect.signature(f).parameters.values())[len(bound):]
        arguments = [argument(text_of(p.annotation), rng, lengths.get((f.__name__, n))) for n, p in enumerate(parameters)]
        if any(a is None for a in arguments):
            stats["not called"] += 1
            return
        ok, result = call(name, lambda: f(*bound, *arguments), f"{what} {arguments}")
        returns = text_of(f.__annotations__.get("return", "None"))
        if ok and result is None and "None" not in returns and "Optional" not in returns:
            found.setdefault((name, "returns None", returns, name), f"{what} {arguments}")

    for _ in range(count * 10):
        for name, f in list(vars(module).items()):
            if inspect.isfunction(f) and not name.startswith("_") and f.__module__ == module.__name__:
                functions(name, f, "")
    for item in items:
        data = pl.Path(item["binary"].replace("$WORK_DIR", str(WORK_DIR))).read_bytes()
        if item.get("hex"):
            lines = [l.split("#")[0] for l in data.decode().split("\n")]
            try:
                data = bytes.fromhex("".join("".join(lines).split()))
            except ValueError:
                stats["input not read"] += 1
                continue
        cls = getattr(module, item["format_name"], None)
        if cls is None or len(data) > 20000:
            stats["input not used"] += 1
            continue
        for n in range(count + 1):
            changed = bytearray(data)
            if n:
                for _ in range(rng.choice([1, 1, 2, 4])):
                    if changed:
                        p = rng.randrange(min(len(changed), rng.choice([8, 64, 20000])))
                        changed[p] = rng.choice([0, 1, 2, 3, 0x7F, 0x80, 0xFF, rng.randrange(256)])
                if rng.random() < 0.2:
                    changed = changed[: rng.randrange(len(changed) + 1)]
            obj = cls()
            ok, _ = call(f"{cls.__name__}.decode", lambda: obj.decode(io.BytesIO(bytes(changed))), item["name"])
            if ok:
                stats["decoded"] += 1
                visit(obj, set(), f"{item['name']} {bytes(changed[:40]).hex()}")
    return source, stats, found


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-j", "--jobs", type=int, default=2)
    parser.add_argument("-n", "--count", type=int, default=30, help="changed copies of each input")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--sources", help="only these .bgn (names without .bgn)")
    parser.add_argument("--ebmgen-option", action="append", default=[], help="with --no-function-check it has to find something")
    args = parser.parse_args()
    by_source = collections.defaultdict(list)
    for item in json.loads((WORK_DIR / "test" / "inputs.json").read_text(encoding="utf-8")):
        source = item["source"].replace("$WORK_DIR", str(WORK_DIR))
        if not args.sources or pl.Path(source).stem in args.sources.split(","):
            by_source[source].append(item)
    total, count = collections.Counter(), 0
    with concurrent.futures.ProcessPoolExecutor(args.jobs, max_tasks_per_child=1) as pool:
        for job in [pool.submit(one, s, i, args.count, args.seed, args.ebmgen_option) for s, i in by_source.items()]:
            source, stats, found = job.result()
            total += stats
            count += len(found)
            for key, what in found.items():
                print(pl.Path(source).name, *key, "|", what[:160], flush=True)
    print(f"{len(by_source)} sources, {count} findings, {dict(total)}")
    return 1 if count else 0


if __name__ == "__main__":
    sys.exit(main())
