#!/usr/bin/env python3
"""An estimate, not a generator: which unictest inputs nast2wirespec could write, by the forms of the
formats that the root format reaches (rebrgen ADR 0080). The rules are those that run.py shows.
It reads the AST of src2json (tool/src2json), not the nast tree.

Usage: python src/core/nast/backends/wirespec/probe/estimate.py [--detail]
"""
import collections
import json
import pathlib as pl
import subprocess as sp
import sys

REPO = pl.Path(__file__).resolve().parents[6]
ROOT = REPO / "rebrgen"
SRC2JSON = REPO / "tool" / "src2json"

GOOD_GROUPS = {8, 16, 32, 64}          # wirespec 0.4.2 reads a group of 24/40/48/56 bits wrong (cases/bits_be, bits40)
GOOD_INTS = {8, 16, 24, 32, 64}        # u8..u64 and u24; signed: 8, 16, 32, 64


def load(src):
    r = sp.run([str(SRC2JSON), src], capture_output=True, text=True)
    return json.loads(r.stdout)


class Ast:
    def __init__(self, d):
        self.n = d["ast"]["node"]
        self.struct_to_format = {}
        self.formats = {}
        for i, node in enumerate(self.n):
            if node["node_type"] == "format":
                body = self.n[node["body"]["body"]]["body"]
                self.struct_to_format[body["struct_type"]] = i
                if node["body"]["ident"] is not None:
                    name = self.n[node["body"]["ident"]]["body"]["ident"]
                    self.formats.setdefault(name, i)

    def t(self, i):
        return self.n[i]["node_type"]

    def b(self, i):
        return self.n[i]["body"]

    def walk_expr(self, i, found):
        """the kinds of the nodes in an expression"""
        if i is None:
            return
        t = self.t(i)
        found.add(t)
        b = self.b(i)
        for key in ("left", "right", "expr", "target", "base", "cond", "then", "els", "index", "callee"):
            if key in b and isinstance(b[key], int) and t not in ("ident",) and not (key == "base" and t in ("ident", "member_access")):
                if key == "base" and t in ("io_operation", "available", "sizeof_", "bit_cast", "cast", "call"):
                    continue
                self.walk_expr(b[key], found)
        if t == "member_access":
            self.walk_expr(b["target"], found)
            member = self.b(b["member"])["ident"]
            if member in ("length", "offset", "align"):
                found.add("." + member)
        if t == "io_operation":
            found.add("io:" + b["method"])
        for a in b.get("arguments") or []:
            if isinstance(a, int):
                self.walk_expr(a, found)

    def format_reasons(self, f, reach):
        """the reasons that format f cannot be written, and the formats it uses"""
        reasons = set()
        fb = self.b(f)
        if fb["state_variables"]:
            reasons.add("state variable")
        if fb["encode_fn"] or fb["decode_fn"]:
            reasons.add("own encode/decode fn")
        if fb["type_parameters"] or fb["generic_base"]:
            reasons.add("generic format")
        fields = []   # in the order of the wire, with the depth of the condition
        exprs = []

        def block(i, depth):
            for e in self.b(i)["elements"]:
                stmt(e, depth)

        def stmt(e, depth):
            t = self.t(e)
            b = self.b(e)
            if t == "field":
                fields.append((e, depth))
            elif t == "if":
                exprs.append(b["cond"])
                block(b["then"], depth + 1)
                if b["els"] is not None:
                    if self.t(b["els"]) == "if":
                        stmt(b["els"], depth)
                    else:
                        block(b["els"], depth + 1)
            elif t == "match":
                if b["trial_match"]:
                    reasons.add("trial match")
                exprs.append(b["cond"])
                for br in b["branch"]:
                    bb = self.b(br)
                    exprs.append(bb["cond"])
                    th = bb["then"]
                    if self.t(th) == "indent_block":
                        block(th, depth + 1)
                    elif self.t(th) == "scoped_statement":
                        stmt(self.b(th)["statement"], depth + 1)
                    else:
                        stmt(th, depth + 1)
            elif t == "scoped_statement":
                stmt(b["statement"], depth)
            elif t == "assert":
                exprs.append(b["cond"])
            elif t == "explicit_error":
                pass
            elif t in ("function", "metadata", "format", "enum", "state"):
                pass
            elif t == "range":
                pass  # `..`: an arm with nothing
            elif t == "specify_order":
                found = set()
                self.walk_expr(b["order"], found)
                reasons.add("bit order setting (unverified)" if b["order_value"] is not None else "dynamic bit order")
            elif t == "loop":
                reasons.add("loop in a format")
            elif t == "return":
                reasons.add("return in a format")
            elif t == "binary":
                if b["op"] in ("=", ":=", "::=") and self.t(b["left"]) == "member_access":
                    found = set()
                    self.walk_expr(b["left"], found)
                    if any(x.startswith("io:") for x in found) or "special_literal" in found:
                        right = set()
                        self.walk_expr(b["right"], right)
                        if right - {"member_access", "ident", "special_literal"} or any(x.startswith("io:") for x in right):
                            reasons.add("dynamic endian / input setting")
                        return
                if b["op"] in ("::=", ":="):
                    return  # a constant or a variable
                reasons.add("assignment in a format")
            elif t in ("io_operation", "call"):
                found = set()
                self.walk_expr(e, found)
                if "io:config_endian_little" in found or "io:config_endian_big" in found:
                    return
                reasons.add("statement " + t)
            else:
                reasons.add("statement " + t)

        block(fb["body"], 0)
        # fields
        group = 0
        group_start = None
        last_eos = None
        for idx, (fi, depth) in enumerate(fields):
            fbody = self.b(fi)
            if fbody["is_state_variable"]:
                continue
            ft = fbody["field_type"]
            if ft is None:
                continue
            if fbody["arguments"] is not None:
                a = self.b(fbody["arguments"])
                if a.get("sub_byte_length") is not None or a.get("sub_byte_begin") is not None:
                    reasons.add("input.subrange")
                elif a.get("alignment") is not None:
                    reasons.add("alignment argument")
                elif a.get("peek") is not None:
                    reasons.add("peek")
                elif a.get("assigns"):
                    reasons.add("field argument")
                elif a["arguments"]:
                    kinds = {self.t(x) for x in a["arguments"]}
                    if self.t(ft) == "array_type" or (self.t(ft) == "ident_type" and self.b(ft)["base"] is not None and self.t(self.b(ft)["base"]) == "struct_type"):
                        reasons.add("argument of an array or a format")
                    elif kinds - {"int_literal", "range", "ident", "member_access", "unary", "cast", "binary", "str_literal"}:
                        reasons.add("field argument")
                    else:
                        for x in a["arguments"]:
                            exprs.append(x)  # a value that the field must have: require
            bits = self.type_bits(ft, reasons, reach, exprs)
            if last_eos is not None:
                reasons.add("[..] before other fields")
            if bits == "eos":
                last_eos = fi
                bits = None
            # bit groups
            if group_start is not None or (bits is not None and bits % 8 != 0):
                if bits is None:
                    reasons.add("bit group with a field of no fixed size")
                    group_start = None
                    group = 0
                    continue
                if group_start is None:
                    group_start = idx
                    group_depth = depth
                elif depth != group_depth:
                    reasons.add("bit group across a condition")
                group += bits
                if group % 8 == 0:
                    if group not in GOOD_GROUPS:
                        reasons.add(f"bit group of {group} bits")
                    group_start = None
                    group = 0
        if group_start is not None:
            reasons.add("bit group not ending at a byte")
        for e in exprs:
            found = set()
            self.walk_expr(e, found)
            if "call" in found:
                if all(self.inlinable(c, set()) for c in self.calls(e)):
                    reasons.add("fn call, inlined (unverified)")
                else:
                    reasons.add("fn call in an expression")
            if "cond" in found:
                reasons.add("if expression")
            if ".offset" in found or ".align" in found or any(x.startswith("io:") for x in found):
                reasons.add("input/offset in an expression")
        return reasons

    def calls(self, e):
        out = []
        def go(i):
            if i is None:
                return
            if self.t(i) == "call":
                out.append(i)
            b = self.b(i)
            for key in ("left", "right", "expr", "target", "cond", "then", "els", "index"):
                if isinstance(b.get(key), int):
                    go(b[key])
            for a in b.get("arguments") or []:
                if isinstance(a, int):
                    go(a)
        go(e)
        return out

    def inlinable(self, call, seen):
        """a call of a fn whose body is one return of an expression that can be inlined"""
        callee = self.b(call)["callee"]
        target = callee
        tb = self.b(target)
        if self.t(target) == "member_access":
            target = tb["member"]
            tb = self.b(target)
        if self.t(target) != "ident":
            return False
        fn = tb.get("base")
        while fn is not None and self.t(fn) == "ident":
            fn = self.b(fn).get("base")
        if fn is None or self.t(fn) != "function" or fn in seen:
            return False
        body = self.b(self.b(fn)["body"])["elements"]
        if len(body) != 1 or self.t(body[0]) != "return":
            return False
        expr = self.b(body[0])["expr"]
        found = set()
        self.walk_expr(expr, found)
        if "cond" in found or any(x.startswith("io:") for x in found):
            return False
        return all(self.inlinable(c, seen | {fn}) for c in self.calls(expr))

    def type_bits(self, t, reasons, reach, exprs):
        tt = self.t(t)
        b = self.b(t)
        if tt == "int_type":
            n = b["bit_size"]
            if n % 8 == 0 and (n not in GOOD_INTS or (b["is_signed"] and n == 24)):
                reasons.add(f"integer of {n} bits")
            if n % 8 != 0 and b["is_signed"]:
                reasons.add("signed bit field")
            return n
        if tt == "bool_type":
            return 1
        if tt == "float_type":
            reasons.add("float")
            return b["bit_size"]
        if tt == "str_literal_type":
            return b["bit_size"]          # split into integers with require
        if tt == "enum_type":
            return b["bit_size"]
        if tt == "ident_type":
            base = b["base"]
            if base is None:
                reasons.add("unresolved type")
                return None
            bt = self.t(base)
            if bt == "struct_type" and base in self.struct_to_format:
                reach.append(self.struct_to_format[base])
                return None
            if bt in ("enum", "enum_type"):
                return b["bit_size"]
            if bt == "format":
                reach.append(base)
                return None
            return self.type_bits(base, reasons, reach, exprs) if bt.endswith("_type") else None
        if tt == "array_type":
            if b["length"] is not None:
                if self.t(b["length"]) == "range":
                    self.type_bits(b["element_type"], reasons, reach, exprs)
                    return "eos"
                exprs.append(b["length"])
            else:
                self.type_bits(b["element_type"], reasons, reach, exprs)
                return "eos"
            et = b["element_type"]
            eb = self.type_bits(et, reasons, reach, exprs)
            if eb is not None and eb != "eos" and eb % 8 != 0:
                reasons.add("array of bit fields")
            if self.t(et) == "array_type":
                reasons.add("array of arrays (not probed)")
            if b["length_value"] is not None and eb is not None and eb != "eos":
                return b["length_value"] * eb
            return None
        if tt == "struct_union_type":
            return None
        if tt == "generic_type":
            reasons.add("generic type")
            return None
        reasons.add("type " + tt)
        return None


def main():
    detail = "--detail" in sys.argv
    xs = json.load(open(ROOT / "test/inputs.json")) + json.load(open(ROOT / "test/inputs_utf8.json"))
    asts = {}
    per_input = collections.Counter()
    reason_inputs = collections.Counter()
    reason_only = collections.Counter()
    roots = {}
    for x in xs:
        src = x["source"].replace("$WORK_DIR", str(ROOT))
        key = (src, x["format_name"])
        if key not in roots:
            if src not in asts:
                asts[src] = Ast(load(src))
            a = asts[src]
            if x["format_name"] not in a.formats:
                roots[key] = {"root format not found"}
            else:
                start = a.formats[x["format_name"]]
                reasons, seen, stack, edges = set(), set(), [start], {}
                while stack:
                    f = stack.pop()
                    if f in seen:
                        continue
                    seen.add(f)
                    reach = []
                    reasons |= a.format_reasons(f, reach)
                    edges[f] = reach
                    stack.extend(reach)
                # a format that reaches itself
                def cyc(f, path):
                    for g in edges.get(f, []):
                        if g in path or cyc(g, path | {g}):
                            return True
                    return False
                if any(cyc(f, {f}) for f in edges):
                    reasons.add("recursive format")
                roots[key] = reasons
        r = roots[key]
        per_input["refused" if r else "writable"] += 1
        for reason in r:
            reason_inputs[reason] += 1
        if len(r) == 1:
            reason_only[next(iter(r))] += 1
    print(f"inputs: {len(xs)}, roots: {len(roots)}")
    print(f"writable: {per_input['writable']} inputs ({sum(1 for r in roots.values() if not r)} roots), refused: {per_input['refused']}")
    print("reason                                   inputs  (the only reason)")
    for reason, n in reason_inputs.most_common():
        print(f"  {reason:38s} {n:6d}  ({reason_only[reason]})")
    if detail:
        for (src, fmt), r in sorted(roots.items()):
            print(pl.Path(src).name, fmt, sorted(r))


if __name__ == "__main__":
    main()
