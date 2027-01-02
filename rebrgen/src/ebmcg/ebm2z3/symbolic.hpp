/*license*/
#pragma once
#include <string_view>

namespace ebm2z3 {
    // The part of a generated module that runs the decoder and the encoder on formulas (ADR 0090).
    constexpr std::string_view symbolic_runtime = R"PYTHON(
# ---- symbolic run ----
# Everything above is an ordinary decoder and encoder. What follows runs the same code on input bytes that are
# unknowns of z3, one path at a time, to find an input for each branch and to check properties of all inputs up
# to a length: python <this file> --help
#
# A run has concrete input bytes, and each value that depends on them carries its formula too (_SymV). A branch
# goes where the concrete value says and keeps the formula of its condition; another path is an input that z3
# finds for the same conditions with the last one turned around. A formula has the value of the Python integer,
# which never overflows: its width follows from the range of the value.

import argparse
import ast
import copy
import heapq
import json
import os
import re
import time
import types
import typing

try:
    import z3
except ImportError:  # the decoder and the encoder above do not need it
    z3 = None


class _SymUnknown(BaseException):
    """A run was given up: nothing is known about its path. It is not an Exception, which the code could catch."""


class _SymV:
    """A value that depends on the input. c: the value in this run; lo, hi: its range for all inputs;
    sort: "i" integer, "b" bool, "f" float; uses: the input variables in it, as bits."""
    __slots__ = ("op", "args", "c", "lo", "hi", "sort", "uses", "term")
    run = None  # the _SymRun that the values belong to
    formats = None  # the names of the module that runs on formulas

    def __init__(self, op, args, c, lo, hi, sort="i", uses=None):
        self.op, self.args, self.c, self.lo, self.hi, self.sort = op, args, c, lo, hi, sort
        if uses is None:
            uses = 0
            for a in args:
                if a.__class__ is _SymV:
                    uses |= a.uses
        self.uses, self.term = uses, None  # term: the z3 expression, when it is needed

    def __bool__(self):
        frame = sys._getframe(1)
        return _sym_truth(self, (frame.f_code.co_name, frame.f_lineno))

    def __index__(self):
        return _SymV.run.concrete(_sym_int(self))

    def __str__(self):
        return builtins.str(self.c)

    def __repr__(self):
        return builtins.repr(self.c)

    def __format__(self, spec):
        return builtins.format(self.c, spec)

    __hash__ = None

    def __add__(self, o): return _sym_arith("add", self, o)
    def __radd__(self, o): return _sym_arith("add", o, self)
    def __sub__(self, o): return _sym_arith("sub", self, o)
    def __rsub__(self, o): return _sym_arith("sub", o, self)
    def __mul__(self, o): return _sym_arith("mul", self, o)
    def __rmul__(self, o): return _sym_arith("mul", o, self)
    def __floordiv__(self, o): return _sym_arith("div", self, o)
    def __rfloordiv__(self, o): return _sym_arith("div", o, self)
    def __mod__(self, o): return _sym_arith("mod", self, o)
    def __rmod__(self, o): return _sym_arith("mod", o, self)
    def __truediv__(self, o): return _sym_float_op("div", self, o)
    def __rtruediv__(self, o): return _sym_float_op("div", o, self)
    def __and__(self, o): return _sym_bits("and", self, o)
    def __rand__(self, o): return _sym_bits("and", o, self)
    def __or__(self, o): return _sym_bits("or", self, o)
    def __ror__(self, o): return _sym_bits("or", o, self)
    def __xor__(self, o): return _sym_bits("xor", self, o)
    def __rxor__(self, o): return _sym_bits("xor", o, self)
    def __lshift__(self, o): return _sym_shift("shl", self, o)
    def __rlshift__(self, o): return _sym_shift("shl", o, self)
    def __rshift__(self, o): return _sym_shift("shr", self, o)
    def __rrshift__(self, o): return _sym_shift("shr", o, self)
    def __neg__(self): return _sym_arith("mul", self, -1)
    def __pos__(self): return _sym_int(self)
    def __invert__(self): return _sym_arith("sub", -1, self)
    def __abs__(self):
        if self.sort == "f":
            return _SymV("fabs", (self,), builtins.abs(self.c), 0, 0, "f")
        v = _sym_int(self)
        return v if v.lo >= 0 else _sym_ite(v < 0, -v, v)
    def __eq__(self, o): return _sym_compare("eq", self, o)
    def __ne__(self, o): return _sym_not(_sym_compare("eq", self, o))
    def __lt__(self, o): return _sym_compare("lt", self, o)
    def __le__(self, o): return _sym_compare("le", self, o)
    def __gt__(self, o): return _sym_compare("lt", o, self)
    def __ge__(self, o): return _sym_compare("le", o, self)


_SYM_MAX_BITS = 4096  # a wider value is given up


def _sym_is(v):
    return v.__class__ is _SymV


def _sym_width(lo, hi):
    if lo >= 0:
        return max(1, hi.bit_length())
    return max((-lo - 1).bit_length(), hi.bit_length() if hi > 0 else 0) + 1


def _sym_make(op, args, c, lo, hi):
    if lo == hi:
        return lo
    if _sym_width(lo, hi) > _SYM_MAX_BITS:
        raise _SymUnknown(f"a value of more than {_SYM_MAX_BITS} bits")
    return _SymV(op, args, c, lo, hi)


def _sym_range(v):
    """(value in this run, lowest, highest) of an integer."""
    return (v.c, v.lo, v.hi) if v.__class__ is _SymV else (v, v, v)


def _sym_int(v, *base):
    """int() that keeps the formula."""
    if v.__class__ is not _SymV:
        return builtins.int(v, *base)
    if v.sort == "i":
        return v
    if v.sort == "b":
        return _SymV("ite", (v, 1, 0), builtins.int(v.c), 0, 1)
    c = builtins.int(v.c)  # raises for a NaN and an infinity, as the plain code
    if not (v > -(2.0 ** 64) and v < 2.0 ** 64):
        raise _SymUnknown("an integer from a float of 2**64 or more")
    return _SymV("f2i", (v,), c, -(1 << 64), 1 << 64)


def _sym_number(v):
    """v as an operand: an integer or a formula of one; None if it is not an integer."""
    if v.__class__ is _SymV:
        return None if v.sort == "f" else _sym_int(v)
    return builtins.int(v) if builtins.isinstance(v, builtins.int) else None


def _sym_arith(op, a, b):
    if builtins.isinstance(a, (_SymBytes, list)) or builtins.isinstance(b, (_SymBytes, list)):
        return NotImplemented
    x, y = _sym_number(a), _sym_number(b)
    if x is None or y is None:
        return _sym_float_op(op, a, b)
    (xc, xl, xh), (yc, yl, yh) = _sym_range(x), _sym_range(y)
    if op == "add":
        return x if y.__class__ is builtins.int and y == 0 else _sym_make(op, (x, y), xc + yc, xl + yl, xh + yh)
    if op == "sub":
        return x if y.__class__ is builtins.int and y == 0 else _sym_make(op, (x, y), xc - yc, xl - yh, xh - yl)
    if op == "mul":
        if y.__class__ is builtins.int and y == 1:
            return x
        corners = (xl * yl, xl * yh, xh * yl, xh * yh)
        return _sym_make(op, (x, y), xc * yc, min(corners), max(corners))
    if y == 0:
        raise ZeroDivisionError("division by zero")
    if y.__class__ is _SymV:
        yc, yl, yh = y.c, y.lo, y.hi
    bound = max(builtins.abs(xl), builtins.abs(xh))
    if op == "div":
        return _sym_make(op, (x, y), xc // yc, 0 if xl >= 0 and yl >= 0 else -bound - 1, bound)
    return _sym_make(op, (x, y), xc % yc, min(0, yl + 1), max(0, min(yh - 1, xh) if xl >= 0 and yl >= 0 else yh - 1))


def _sym_bits(op, a, b):
    if a.__class__ is bool or b.__class__ is bool or (_sym_is(a) and a.sort == "b") or (_sym_is(b) and b.sort == "b"):
        if op == "and" and (a is False or b is False):
            return False
    x, y = _sym_number(a), _sym_number(b)
    if x is None or y is None:
        return NotImplemented
    if x.__class__ is not _SymV:
        x, y = y, x
    (xc, xl, xh), (yc, yl, yh) = _sym_range(x), _sym_range(y)
    if op == "and":
        if y.__class__ is builtins.int and xl >= 0 and y & ((1 << xh.bit_length()) - 1) == (1 << xh.bit_length()) - 1:
            return x  # the mask has all bits that x can have
        if xl >= 0 or yl >= 0:
            return _sym_make(op, (x, y), xc & yc, 0, xh if yl < 0 else yh if xl < 0 else min(xh, yh))
    elif y.__class__ is builtins.int and y == 0:
        return x
    c = xc & yc if op == "and" else xc | yc if op == "or" else xc ^ yc
    if xl >= 0 and yl >= 0:
        return _sym_make(op, (x, y), c, max(xl, yl) if op == "or" else 0, (1 << max(xh.bit_length(), yh.bit_length())) - 1)
    bits = max(_sym_width(min(xl, -1), xh), _sym_width(min(yl, -1), yh)) - 1
    return _sym_make(op, (x, y), c, -(1 << bits), (1 << bits) - 1)


def _sym_shift(op, a, b):
    x, y = _sym_number(a), _sym_number(b)
    if x is None or y is None:
        return NotImplemented
    if y < 0:
        raise ValueError("negative shift count")
    (xc, xl, xh), (yc, yl, yh) = _sym_range(x), _sym_range(y)
    yl = max(yl, 0)
    if y.__class__ is builtins.int and y == 0:
        return x
    if op == "shr":
        return _sym_make(op, (x, y), xc >> yc, xl >> (yl if xl < 0 else yh), xh >> (yh if xh < 0 else yl))
    if yh > _SYM_MAX_BITS:
        y = yc = yl = yh = builtins.range(_SYM_MAX_BITS)[y]  # one value of the count at a time
    return _sym_make(op, (x, y), xc << yc, xl << (yh if xl < 0 else yl), xh << (yh if xh > 0 else yl))


def _sym_not(v):
    if v.__class__ is not _SymV:
        return NotImplemented if v is NotImplemented else not v
    if v.op == "not":
        return v.args[0]
    return _SymV("not", (v,), not v.c, 0, 1, "b")


def _sym_all(conditions):
    """The conjunction, without a branch."""
    left = []
    for v in conditions:
        if v.__class__ is _SymV:
            left.append(v)
        elif not v:
            return False
    if not left:
        return True
    return left[0] if builtins.len(left) == 1 else _SymV("all", tuple(left), builtins.all(v.c for v in left), 0, 1, "b")


def _sym_ite(condition, a, b):
    if condition.__class__ is not _SymV:
        return a if condition else b
    (ac, al, ah), (bc, bl, bh) = _sym_range(a), _sym_range(b)
    return _sym_make("ite", (condition, a, b), ac if condition.c else bc, min(al, bl), max(ah, bh))


def _sym_compare(op, a, b):
    x, y = _sym_number(a), _sym_number(b)
    if x is None or y is None:
        if builtins.isinstance(a, (_SymV, builtins.int, builtins.float)) and builtins.isinstance(b, (_SymV, builtins.int, builtins.float)):
            x, y = _sym_float(a), _sym_float(b)
            if not _sym_is(x) and not _sym_is(y):
                return x == y if op == "eq" else x < y if op == "lt" else x <= y
            xc, yc = (v.c if _sym_is(v) else v for v in (x, y))
            return _SymV(op, (x, y), xc == yc if op == "eq" else xc < yc if op == "lt" else xc <= yc, 0, 1, "b")
        elif op == "eq":
            return False  # None, for one
        else:
            raise TypeError("a value of the input is compared with " + builtins.type(b if _sym_is(a) else a).__name__)
    (xc, xl, xh), (yc, yl, yh) = _sym_range(x), _sym_range(y)
    if op == "eq":
        if xh < yl or yh < xl:
            return False
        return _SymV(op, (x, y), xc == yc, 0, 1, "b")
    if xh < yl or (op == "le" and xh <= yl):
        return True
    if xl > yh or (op == "lt" and xl >= yh):
        return False
    return _SymV(op, (x, y), xc < yc if op == "lt" else xc <= yc, 0, 1, "b")


def _sym_truth(v, site):
    """The value of a condition in this run; another run takes the other one."""
    if v.__class__ is not _SymV:
        return builtins.bool(v)
    if v.sort != "b":
        v = v != 0
        if v.__class__ is not _SymV:
            return v
    return _SymV.run.branch(v, site)


# A float is the formula of an IEEE 754 double


def _sym_float(v):
    if v.__class__ is not _SymV:
        return builtins.float(v)
    if v.sort == "f":
        return v
    v = _sym_int(v)
    return _SymV("i2f", (v,), builtins.float(v.c), 0, 0, "f")


def _sym_float_op(op, a, b):
    for v in (a, b):
        if not builtins.isinstance(v, (_SymV, builtins.int, builtins.float)):
            return NotImplemented
    if op == "mod" or (op == "div" and _sym_truth(_sym_compare("eq", b, 0.0), "float division by zero")):
        raise _SymUnknown(f"{op} of floats") if op == "mod" else ZeroDivisionError("float division by zero")
    x, y = _sym_float(a), _sym_float(b)
    xc, yc = (v.c if _sym_is(v) else v for v in (x, y))
    if not _sym_is(x) and not _sym_is(y):
        return xc + yc if op == "add" else xc - yc if op == "sub" else xc * yc if op == "mul" else xc / yc
    c = xc + yc if op == "add" else xc - yc if op == "sub" else xc * yc if op == "mul" else xc / yc
    return _SymV("f" + op, (x, y), c, 0, 0, "f")


_SYM_FLOATS = {"e": (16, 5, 11), "f": (32, 8, 24), "d": (64, 11, 53)}
_SYM_INTS = {"b": (1, True), "B": (1, False), "h": (2, True), "H": (2, False), "i": (4, True), "I": (4, False), "q": (8, True), "Q": (8, False)}


class _SymStruct:
    """struct, for the formats of one value that the generated code has."""
    @staticmethod
    def pack(form, v):
        if v.__class__ is not _SymV:
            return _SymBytes(struct.pack(form, v))
        code = form[-1]
        if code in _SYM_FLOATS:
            v = _sym_float(v)
            size, exponent, mantissa = _SYM_FLOATS[code]
            bits = builtins.int.from_bytes(struct.pack(">" + code, v.c), "big")
            if v.op == "bits2f" and v.args[1] == size:
                source, rest = v.args[0], (1 << mantissa - 1) - 1
                infinity = ((1 << exponent) - 1) << mantissa - 1
                # a signaling NaN becomes a quiet one when it goes through a double
                v = source if size == 64 else _sym_ite((source & (infinity | rest)) > infinity, source | 1 << mantissa - 2, source)
            else:
                v = _SymV("f2bits", (v, size), bits, 0, (1 << size) - 1)
            size //= 8
        elif code in _SYM_INTS:
            size, signed = _SYM_INTS[code]
            low = -(1 << size * 8 - 1) if signed else 0
            if not _sym_truth(_sym_all((v >= low, v < low + (1 << size * 8))), "struct.pack"):
                raise struct.error("the value is out of range")
            v = _sym_int(v)
        else:
            raise _SymUnknown("struct.pack of " + form)
        data = [(v >> 8 * i) & 255 for i in builtins.range(size)]
        whole = _SymBytes(data if _sym_little(form) else data[::-1])
        whole.whole = (form[0], v)
        return whole

    @staticmethod
    def unpack(form, data):
        if not builtins.any(_sym_is(b) for b in data):
            return struct.unpack(form, builtins.bytes(data))
        code = form[-1]
        if code == "s":
            return (_SymBytes(data),)
        size = _SYM_FLOATS[code][0] // 8 if code in _SYM_FLOATS else _SYM_INTS[code][0]
        if builtins.len(data) != size:
            raise struct.error(f"unpack needs {size} bytes")
        whole = builtins.getattr(data, "whole", None)
        if whole and whole[0] == form[0]:
            v = whole[1]
        else:
            v = 0
            for b in (data[::-1] if _sym_little(form) else data):
                v = v << 8 | b
        if code in _SYM_FLOATS:
            if not _sym_is(v):
                return struct.unpack(">" + code, v.to_bytes(size, "big"))
            return (_SymV("bits2f", (v, size * 8), struct.unpack(">" + code, v.c.to_bytes(size, "big"))[0], 0, 0, "f"),)
        if _SYM_INTS[code][1]:
            sign = 1 << size * 8 - 1
            v = (v ^ sign) - sign
        return (v,)


def _sym_little(form):
    return form[0] == "<" or (form[0] not in ">!" and sys.byteorder == "little")


# The bytes and the stream of the generated code


class _SymBytes(list):
    """bytes and bytearray whose elements can be formulas."""
    def __init__(self, source=()):
        if _sym_is(source) or builtins.isinstance(source, builtins.int):
            source = [0] * builtins.range(1 << 24)[source]
        super().__init__(source)

    def __getitem__(self, i):
        r = super().__getitem__(i)
        return _SymBytes(r) if builtins.isinstance(i, slice) else r

    def __setitem__(self, i, v):
        if not builtins.isinstance(i, slice) and not _sym_truth(_sym_all((v >= 0, v <= 255)), "byte"):
            raise ValueError("byte must be in range(0, 256)")
        super().__setitem__(i, v)

    def __add__(self, o): return _SymBytes(list(self) + list(o))
    def __radd__(self, o): return _SymBytes(list(o) + list(self))
    def __mul__(self, n): return _SymBytes(list(self) * n)
    def __eq__(self, o):
        if not builtins.isinstance(o, (list, builtins.bytes, builtins.bytearray)):
            return False
        return builtins.len(self) == builtins.len(o) and _sym_all(a == b for a, b in builtins.zip(self, o))
    def __ne__(self, o): return _sym_not(self == o)
    __hash__ = None
    def join(self, parts):
        r = _SymBytes()
        for p in parts:
            r.extend(p)
        return r
    def startswith(self, o): return self[:builtins.len(o)] == o
    def concrete(self): return builtins.bytes(b.c if _sym_is(b) else b for b in self)


class _SymStream:
    """io.BytesIO"""
    def __init__(self, data=()):
        self.data, self.position, self.fields = _SymBytes(data), 0, []  # fields: (end, path) of what was read
    def seekable(self): return True
    def readable(self): return True
    def tell(self): return self.position
    def getvalue(self): return _SymBytes(self.data)
    def getbuffer(self): return _SymBuffer(builtins.len(self.data))
    def left(self): return max(0, builtins.len(self.data) - self.position)
    def seek(self, offset, whence=0):
        offset = builtins.range(1 << 62)[offset] if _sym_is(offset) else offset
        offset += self.position if whence == 1 else builtins.len(self.data) if whence == 2 else 0
        if offset < 0:
            raise ValueError("negative seek value")
        self.position = offset
        return offset
    def read(self, size=-1):
        if size is None or size < 0:
            size = self.left()
        elif size > self.left():
            size = self.left()
        size = builtins.range(1 << 62)[size]
        data = self.data[self.position:self.position + size]
        self.position += builtins.len(data)
        return data
    def write(self, data):
        end = self.position + builtins.len(data)
        list.__setitem__(self.data, slice(self.position, end), data)
        self.position = end
        return builtins.len(data)


class _SymBuffer:
    def __init__(self, nbytes):
        self.nbytes = nbytes


# What the instrumented code calls


class _SymSite:
    """A branch of the generated code."""
    def __init__(self, kind, function, line, text):
        self.kind, self.function, self.line, self.text = kind, function, line, text
        self.names = {"read": ("read", "too short"), "failure": ("raised",)}.get(kind, ("true", "false"))

    def __str__(self):
        return f"{self.function}: {self.text}"


def _sym_if(site, condition):
    taken = _sym_truth(condition, site)
    _SymV.run.reach(site, 0 if taken else 1)
    return taken


def _sym_index(sequence, i):
    """An index that is inside the sequence: Python takes -1 as the last element, other languages do not."""
    if not _sym_truth(_sym_all((i >= 0, i < builtins.len(sequence))), "index"):
        raise IndexError(f"index {i} of {builtins.len(sequence)} elements")
    return builtins.range(builtins.len(sequence))[i] if _sym_is(i) else i


def _sym_read(site, read_exact, short, stream, size, path, who=""):
    if _sym_is(size) and builtins.isinstance(stream, _SymStream) and size >= 0:
        left = stream.left()
        if not _sym_truth(size <= left, site) and not size >> 63:
            _SymV.run.reach(site, 1)
            raise short(stream, path, size, left, who)
    try:
        data = read_exact(stream, size, path, who)
    except EOFError:
        _SymV.run.reach(site, 1)
        raise
    _SymV.run.reach(site, 0)
    if builtins.isinstance(stream, _SymStream):
        stream.fields.append((stream.position, path))
    return data


class _SymInstrument(ast.NodeTransformer):
    """Gives each branch of the formats a number, and makes the code ready for formulas."""
    def __init__(self, source):
        self.source, self.sites, self.names, self.in_format = source, [], [], False

    def site(self, kind, node, text=None):
        text = ast.get_source_segment(self.source, node) if text is None else text
        self.sites.append(_SymSite(kind, ".".join(self.names), node.lineno, " ".join(text.split())))
        return ast.Constant(builtins.len(self.sites) - 1)

    def call(self, name, *args):
        return ast.Call(ast.Name(name, ast.Load()), list(args), [])

    def visit_ClassDef(self, node):
        outer, self.in_format = self.in_format, self.in_format or builtins.any("dataclass" in ast.dump(d) for d in node.decorator_list)
        self.names.append(node.name)
        node = self.generic_visit(node)
        self.names.pop()
        self.in_format = outer
        return node

    def visit_FunctionDef(self, node):
        if self.names:
            self.names.append(node.name)
            node.body = self.block(node.body)
            self.names.pop()
            return node
        return self.generic_visit(node)

    def block(self, statements):
        visited = [self.visit(s) for s in statements]
        return [s for v in visited for s in (v if builtins.isinstance(v, list) else [v])]

    def condition(self, node):
        text = ast.get_source_segment(self.source, node.test) or ""
        test = self.visit(node.test)
        # the type of an object in memory and of the stream is not a branch of the format
        if not self.in_format or builtins.isinstance(node.test, ast.Constant) or builtins.any(w in text for w in ("isinstance(", "seekable(", "hasattr(", " is None")):
            return test
        return self.call("_sym_if", self.site("while" if builtins.isinstance(node, ast.While) else "if", node.test), test)

    def visit_If(self, node):
        test = self.condition(node)
        node.body = self.block(node.body)
        node.orelse = self.block(node.orelse)
        node.test = test
        return node

    visit_While = visit_If

    def visit_IfExp(self, node):
        if "_value2member_map_" in ast.dump(node.test):
            return self.visit(node.orelse)  # the integer, and not the member of the enum
        test = self.condition(node)
        return ast.IfExp(test, self.visit(node.body), self.visit(node.orelse))

    def visit_Raise(self, node):
        if self.in_format and builtins.isinstance(node.exc, ast.Call) and "bgn_error" in ast.dump(node.exc.func):
            args = node.exc.args
            text = ": ".join(ast.literal_eval(a) if builtins.isinstance(a, ast.Constant) else "..." for a in args[1:3])
            site = self.site("failure", node, text)
            node = self.generic_visit(node)
            return [ast.Expr(self.call("_sym_raise", site)), node]
        return self.generic_visit(node)

    def visit_Call(self, node):
        name = node.func.id if builtins.isinstance(node.func, ast.Name) else ""
        node = self.generic_visit(node)
        if self.in_format and name == "_bgn_read_exact":
            path = node.args[2].value if builtins.isinstance(node.args[2], ast.Constant) else "the input"
            functions = (ast.Name(n, ast.Load()) for n in ("_bgn_read_exact", "_bgn_short"))
            return self.call("_sym_read", self.site("read", node, "read " + path), *functions, *node.args)
        return node

    def visit_Subscript(self, node):
        node = self.generic_visit(node)
        if self.in_format and not builtins.isinstance(node.slice, (ast.Slice, ast.Constant)) and builtins.isinstance(node.value, (ast.Name, ast.Attribute)):
            value = copy.deepcopy(node.value)
            value.ctx = ast.Load()
            node.slice = self.call("_sym_index", value, node.slice)
        return node

    def visit_Constant(self, node):
        return self.call("bytes", node) if builtins.isinstance(node.value, builtins.bytes) else node

    def visit_Import(self, node):
        return ast.Pass()

    visit_ImportFrom = visit_Import

    def visit_AnnAssign(self, node):
        node.value = node.value and self.visit(node.value)
        node.target = self.visit(node.target)
        return node


def _sym_raise(site):
    _SymV.run.reach(site, 0)


def _sym_isinstance(v, kinds):
    return builtins.isinstance(v, kinds) or (_sym_is(v) and _SymInt in (kinds if builtins.isinstance(kinds, tuple) else (kinds,)))


class _SymInt(builtins.int):
    """The name int in the instrumented code."""
    def __new__(cls, *args):
        return _sym_int(*args) if args else 0


class _SymFloat(builtins.float):
    def __new__(cls, *args):
        return _sym_float(*args) if args else 0.0


def _sym_load():
    """The code above the mark, as a module that runs on formulas; with its branches."""
    with open(__file__, encoding="utf-8") as f:
        source = f.read()
    source = source[:source.rindex("\n# ---- symbolic " + "run ----\n")]
    instrument = _SymInstrument(source)
    tree = ast.fix_missing_locations(instrument.visit(ast.parse(source)))
    module = types.ModuleType("_sym_formats")
    shadow = types.SimpleNamespace(**builtins.__dict__)
    shadow.int, shadow.float, shadow.bytes, shadow.bytearray, shadow.isinstance = _SymInt, _SymFloat, _SymBytes, _SymBytes, _sym_isinstance
    shadow.range = lambda *a: builtins.range(*(builtins.range(1 << 24)[i] if _sym_is(i) else i for i in a))
    module.__dict__.update(
        builtins=shadow, int=_SymInt, float=_SymFloat, bytes=_SymBytes, bytearray=_SymBytes, isinstance=_sym_isinstance, range=shadow.range,
        io=types.SimpleNamespace(BytesIO=_SymStream, BufferedReader=(), SEEK_CUR=1), struct=_SymStruct, enum=enum, sys=sys, dataclasses=dataclasses,
        Any=Any, Union=Union, BinaryIO=BinaryIO, Optional=Optional,
        _sym_if=_sym_if, _sym_index=_sym_index, _sym_read=_sym_read, _sym_raise=_sym_raise)
    sys.modules[module.__name__] = module
    exec(compile(tree, __file__, "exec"), module.__dict__)
    _SymV.formats = module.__dict__
    return module, instrument.sites


# The formulas for z3, and the search


def _sym_resize(term, lo, width, to):
    if width == to:
        return term
    if width > to:
        return z3.Extract(to - 1, 0, term)
    return z3.ZeroExt(to - width, term) if lo >= 0 else z3.SignExt(to - width, term)


def _sym_bitvector(v, width):
    if v.__class__ is not _SymV:
        return z3.BitVecVal(v & ((1 << width) - 1), width)
    return _sym_resize(v.term, v.lo, _sym_width(v.lo, v.hi), width)


def _sym_double(v):
    if v.__class__ is _SymV:
        return v.term
    return z3.fpBVToFP(z3.BitVecVal(builtins.int.from_bytes(struct.pack(">d", v), "big"), 64), z3.FPSort(11, 53))


def _sym_narrow(op, a, b):
    """The sides of a comparison in the type of the field, if they are values of one: z3 is much faster then."""
    sizes = {v.args[1] for v in (a, b) if _sym_is(v) and v.op == "bits2f"}
    if builtins.len(sizes) != 1 or builtins.any(_sym_is(v) and v.op != "bits2f" for v in (a, b)):
        return None
    size, exponent, mantissa = builtins.next(f for f in _SYM_FLOATS.values() if f[0] in sizes)
    code = {16: "e", 32: "f", 64: "d"}[size]
    def side(v, up):
        if _sym_is(v):
            return _sym_bitvector(v.args[0], size)
        try:
            bits = builtins.int.from_bytes(struct.pack(">" + code, v), "big")
        except OverflowError:  # the nearest is an infinity
            bits = (((1 << exponent) - 1) << mantissa - 1) | (1 << size - 1 if v < 0 else 0)
        near = struct.unpack(">" + code, bits.to_bytes(size // 8, "big"))[0]
        if v == v and near != v:
            if op == "eq":
                return None
            if (near < v) == up:  # the next one away from zero, or towards it
                bits += 1 if (v > 0) == up else -1
        return z3.BitVecVal(bits, size)
    # v < 0.1 is v < (the next value of the field above 0.1), and v <= 0.1 is v <= (the one below)
    sides = (side(a, op == "le"), side(b, op == "lt"))
    return None if builtins.any(t is None for t in sides) else tuple(z3.fpBVToFP(t, z3.FPSort(exponent, mantissa)) for t in sides)


def _sym_term(v):
    """The z3 expression of a formula, which is made once."""
    work = [v]
    while work:
        v = work[-1]
        if v.term is None:
            missing = [a for a in v.args if a.__class__ is _SymV and a.term is None]
            if missing:
                work.extend(missing)
                continue
            v.term = _sym_make_term(v, v.op, v.args)
        work.pop()
    return v.term


_SYM_SAME_WIDTH = {"add": lambda x, y: x + y, "sub": lambda x, y: x - y, "mul": lambda x, y: x * y,
                   "and": lambda x, y: x & y, "or": lambda x, y: x | y, "xor": lambda x, y: x ^ y}


def _sym_make_term(v, op, args):
    width = _sym_width(v.lo, v.hi)
    if op == "var":
        return z3.BitVec(f"x{args[0]}", width)
    if op in _SYM_SAME_WIDTH:
        return _SYM_SAME_WIDTH[op](_sym_bitvector(args[0], width), _sym_bitvector(args[1], width))
    if op == "not":
        return z3.Not(args[0].term)
    if op == "all":
        return z3.And(*(a.term for a in args))
    if op == "ite":
        return z3.If(args[0].term, _sym_bitvector(args[1], width), _sym_bitvector(args[2], width))
    if op in ("eq", "lt", "le") and builtins.any((a.sort == "f") if _sym_is(a) else builtins.isinstance(a, builtins.float) for a in args):
        x, y = _sym_narrow(op, *args) or (_sym_double(args[0]), _sym_double(args[1]))
        return {"eq": z3.fpEQ, "lt": z3.fpLT, "le": z3.fpLEQ}[op](x, y)
    if op in ("eq", "lt", "le", "div", "mod", "shl", "shr"):
        (_, xl, xh), (_, yl, yh) = _sym_range(args[0]), _sym_range(args[1])
        signed = xl < 0 or yl < 0
        w = max(_sym_width(min(xl, -1) if signed else xl, xh), _sym_width(min(yl, -1) if signed else yl, yh))
        if op == "shl":
            w = max(w, width)
        elif op == "div" and signed:
            w += 2
        x, y = _sym_bitvector(args[0], w), _sym_bitvector(args[1], w)
        if op == "eq":
            return x == y
        if op == "lt":
            return x < y if signed else z3.ULT(x, y)
        if op == "le":
            return x <= y if signed else z3.ULE(x, y)
        if op == "shl":
            term = x << y
        elif op == "shr":
            term = x >> y if xl < 0 else z3.LShR(x, y)
        elif not signed:
            term = z3.UDiv(x, y) if op == "div" else z3.URem(x, y)
        elif op == "mod":
            term = x % y  # bvsmod has the sign of the divisor, as % of Python
        else:
            term = (x - x % y) / y
        return _sym_resize(term, -1 if xl < 0 or (signed and op != "shr") else 0, w, width)
    double = z3.FPSort(11, 53)
    if op == "i2f":
        term = args[0].term
        return z3.fpSignedToFP(z3.RNE(), term, double) if args[0].lo < 0 else z3.fpUnsignedToFP(z3.RNE(), term, double)
    if op == "f2i":
        return z3.fpToSBV(z3.RTZ(), _sym_double(args[0]), z3.BitVecSort(width))
    if op in ("bits2f", "f2bits"):
        sort = z3.FPSort(*builtins.next(f[1:] for f in _SYM_FLOATS.values() if f[0] == args[1]))
        if op == "bits2f":
            term = z3.fpBVToFP(_sym_bitvector(args[0], args[1]), sort)
            return term if args[1] == 64 else z3.fpFPToFP(z3.RNE(), term, double)
        return z3.fpToIEEEBV(z3.fpFPToFP(z3.RNE(), _sym_double(args[0]), sort))
    if op == "fabs":
        return z3.fpAbs(args[0].term)
    call = {"fadd": z3.fpAdd, "fsub": z3.fpSub, "fmul": z3.fpMul, "fdiv": z3.fpDiv}[op]
    return call(z3.RNE(), _sym_double(args[0]), _sym_double(args[1]))


class _SymNode:
    """A decision in the tree of all runs: a condition, or a value that the code needs as a number."""
    __slots__ = ("formula", "site", "parent", "outcome", "children", "values", "depth", "queued", "kind")

    def __init__(self, kind, formula, site, parent, outcome, values):
        self.kind, self.formula, self.site, self.parent, self.outcome, self.values = kind, formula, site, parent, outcome, values
        self.children, self.queued, self.depth = {}, False, parent.depth + 1 if parent else 0


class _SymRun:
    """One run of the code on the concrete values of the variables."""
    def __init__(self, search, values):
        self.search, self.values, self.node, self.outcome, self.steps = search, values, search.root, None, 0

    def variable(self, key, bits, start=0):
        """An unknown of some bits: the n-th byte of the input, or a value of the object at a path. Its value in
        this run is start, if z3 did not choose one."""
        key = (key, bits)
        n = self.search.variables.setdefault(key, builtins.len(self.search.variables))
        return _SymV("var", (n,), self.values.setdefault(key, start), 0, (1 << bits) - 1, "i", 1 << n)

    def choose(self, key, count, start, place):
        """One of the numbers below count; the other ones in other runs, first those that no run had at this place."""
        v = self.variable(key, _sym_width(0, count - 1), start)
        if not _sym_truth(v < count, "choice"):
            raise _SymEnd()
        self.step("value", v, ("choice", place, count), v.c)
        return v.c

    def step(self, kind, formula, site, outcome):
        self.steps += 1
        if self.steps > self.search.max_steps:
            raise _SymUnknown(f"more than {self.search.max_steps} decisions in one run")
        node = self.node.children.get(self.outcome)
        if node is None:
            node = self.node.children[self.outcome] = _SymNode(kind, formula, site, self.node, self.outcome, self.values)
        node.children.setdefault(outcome, None)
        self.search.passed.setdefault(site, set()).add(outcome)
        self.search.push(node)
        self.node, self.outcome = node, outcome

    def branch(self, condition, site):
        self.step("branch", condition, site, condition.c)
        return condition.c

    def concrete(self, v):
        if v.__class__ is not _SymV:
            return v
        if v.hi > self.search.max_value and not _sym_truth(v <= self.search.max_value, "value limit"):
            raise _SymUnknown(f"a count, an index or an offset of more than {self.search.max_value}")
        self.step("value", v, None, v.c)
        return v.c

    def reach(self, site, outcome):
        self.search.reached_in_run.add((site, outcome))

    def check(self, condition, what):
        """Is the condition true for all inputs of this path? False if it is not in this run."""
        if condition.__class__ is not _SymV:
            return condition
        self.step("check", condition, what, condition.c)
        return condition.c


class _SymSearch:
    """All paths for the inputs of one length, those to a new branch first."""
    def __init__(self, reached, max_steps, max_value, solver):
        self.reached, self.max_steps, self.max_value, self.solver = reached, max_steps, max_value, solver
        self.root = _SymNode("root", None, None, None, None, None)
        self.variables = {}  # (the place of an unknown, its bits) -> its number
        self.queue, self.count, self.unknown, self.checks = [], 0, 0, builtins.dict(proved=0, failed=0, unknown=0)
        self.reached_in_run = set()
        self.passed = {}  # the place of a decision -> the ways that were taken there
        self.turned = None  # the decision that the next run has to take another way, and the number of ways before it

    def finished(self):
        """Were all paths followed? If not, what was not found is unknown."""
        return not self.queue and not self.unknown

    def rank(self, node):
        """What to turn around first: 0 for a branch or a case of a union that no run has taken."""
        if node.kind == "check":
            return 1
        passed = self.passed.get(node.site, ())
        if node.kind == "value":
            return 0 if node.site and builtins.len(passed) < node.site[2] else 2 + builtins.len(node.children)
        if builtins.isinstance(node.site, builtins.int):
            return 0 if (node.site, 1 if True in node.children else 0) not in self.reached else 2
        return 1 if builtins.len(passed) < 2 else 2

    def push(self, node):
        if node.queued or (node.kind != "value" and builtins.len(node.children) == 2) or (node.kind == "check" and False in node.children):
            return
        node.queued = True
        self.count += 1
        heapq.heappush(self.queue, (self.rank(node), node.depth, self.count, node))

    def next_input(self, deadline):
        """The values of a run that takes another way, or None: nothing is left (the queue is empty) or the time is over."""
        while self.queue:
            if time.monotonic() > deadline:
                return None
            rank, depth, _, node = heapq.heappop(self.queue)
            now = self.rank(node)
            if now > rank:
                self.count += 1
                heapq.heappush(self.queue, (now, depth, self.count, node))
                continue
            node.queued = False
            if node.kind != "value" and builtins.len(node.children) == 2:
                continue
            if node.kind == "value":
                wanted = [_sym_not(node.formula == c) for c in node.children]
            else:
                wanted = [_sym_not(node.formula) if True in node.children else node.formula]
            values = self.solve(node, wanted)
            if node.kind == "check":
                self.checks["unknown" if values is z3.unknown else "proved" if values is None else "failed"] += 1
            if values is z3.unknown:
                self.unknown += 1
            elif values is not None:
                self.turned = (node, builtins.len(node.children))
                return values
        return None

    def solve(self, node, wanted):
        # only the conditions that share a variable with the wanted ones, directly or not: the rest stays true
        uses = 0
        for v in wanted:
            uses |= v.uses
        others, parent, outcome = [], node.parent, node.outcome
        while parent is not None and parent.formula is not None:
            f = parent.formula
            others.append((f == outcome) if parent.kind == "value" else f if outcome else _sym_not(f))
            parent, outcome = parent.parent, parent.outcome
        chosen, grown = list(wanted), True
        while grown:
            grown, rest = False, []
            for v in others:
                if v.uses & uses:
                    grown = grown or bool(v.uses & ~uses)
                    uses |= v.uses
                    chosen.append(v)
                else:
                    rest.append(v)
            others = rest
        solver = self.solver
        solver.push()
        for v in chosen:
            solver.add(_sym_term(v))
        answer = solver.check()
        values = None if answer == z3.unsat else z3.unknown  # the one object: check() makes a new one each time
        if answer == z3.sat:
            model = solver.model()
            values, keys = builtins.dict(node.values), list(self.variables)
            for d in model.decls():
                if d.name()[0] == "x":
                    values[keys[builtins.int(d.name()[1:])]] = model[d].as_long()
        solver.pop()
        return values


class _SymFormat:
    """A format that is explored, with the inputs found."""
    def __init__(self, name, module, sites, options):
        self.name, self.cls, self.module, self.sites, self.options = name, builtins.getattr(module, name), module, sites, options
        self.reached = {}   # (site, outcome) -> the shortest input
        self.outcomes = {}  # how a decode ends -> the shortest input
        self.refused = {}   # how the encode of a built value ends -> the value
        self.outputs = {}   # the bytes of built values, in the order they were found
        self.findings = {}  # what does not hold -> the shortest input
        self.runs, self.searches = 0, []

    def note(self, table, key, data, detail=""):
        old = table.get(key)
        # an input is told by its length, a built value by its text
        if old is None or (data is not None and (old[0] is None or builtins.len(data) < builtins.len(old[0]))):
            table[key] = (data, detail)

    def execute(self, search, values, length):
        """One run: a decode of so many bytes and the checks that were asked for, or (None) the encode of a built value."""
        self.runs += 1
        run = _SymV.run = _SymRun(search, values)
        search.reached_in_run.clear()
        data = None if length is None else builtins.bytes(values.get((n, 8), 0) for n in builtins.range(length))
        try:
            self.built(run) if length is None else self.follow(run, length, data)
        except _SymUnknown as e:
            search.unknown += 1
            self.note(self.outcomes, ("gave up", builtins.str(e)), data)
        except RecursionError:
            search.unknown += 1
            self.note(self.outcomes, ("gave up", "recursion is too deep"), data)
        for key in search.reached_in_run:
            self.note(self.reached, key, data)
        if search.turned and builtins.len(search.turned[0].children) == search.turned[1]:
            search.turned[0].queued = True  # z3 and the run do not agree: do not try it again
            search.unknown += 1
            self.note(self.findings, ("internal error", "the run does not follow the formulas"), data, builtins.str(search.turned[0].site))
        return run

    def guarded(self, what, data, call, *args):
        """(True, result) or (False, the BgnError); another exception is a finding and ends the run."""
        try:
            return True, call(*args)
        except self.module.BgnError as e:
            return False, e
        except (RecursionError, MemoryError):
            raise
        except Exception as e:
            where = e.__traceback__
            while where.tb_next:
                where = where.tb_next
            self.note(self.findings, (what, builtins.type(e).__name__), data, f"{e} (line {where.tb_lineno})")
            raise _SymEnd()

    def follow(self, run, length, data):
        checks = self.options.check
        stream, value = _SymStream([run.variable(n, 8) for n in builtins.range(length)]), self.cls()
        try:
            ok, error = self.guarded("decode", data, value.decode, stream)
            if not ok:
                self.note(self.outcomes, ("refused", error.kind, error.path, _sym_message(error)), data)
                return
            self.note(self.outcomes, ("decoded",), data)
            if "fn" in checks:
                for name, call in _sym_functions(value):
                    self.guarded("fn " + name, data, call)
            if "roundtrip" in checks:
                out = _SymStream()
                ok, error = self.guarded("encode", data, _sym_copy(value).encode, out)
                if not ok:
                    self.note(self.findings, ("encode(decode(x)) is refused", error.path), data, _sym_message(error))
                else:
                    read, written = stream.data[:stream.position], out.data
                    if builtins.len(read) != builtins.len(written):
                        self.note(self.findings, ("encode(decode(x)) != x", "length"), data, f"{builtins.len(written)} bytes for {builtins.len(read)}")
                    elif not run.check(read == written, "roundtrip"):
                        at = builtins.next(i for i, (a, b) in builtins.enumerate(builtins.zip(read.concrete(), written.concrete())) if a != b)
                        field = builtins.next((path for end, path in stream.fields if at < end), "the last field")
                        self.note(self.findings, ("encode(decode(x)) != x", field), data, f"byte {at} of {written.concrete().hex()}")
        except _SymEnd:
            pass

    def built(self, run):
        """One run for a value that is made in memory."""
        try:
            value = _sym_new(run, self.cls, None, self.name, self.name, self.options.max_depth)
            self.written(run, value)
        except _SymEnd:
            pass

    def written(self, run, built):
        """Is a value, if encode takes it, what decode gives back?"""
        data, out = None, _SymStream()
        ok, error = self.guarded("encode of a built value", data, _sym_copy(built).encode, out)
        text = builtins.str(built)
        if not ok:
            self.note(self.refused, (error.kind, error.path, _sym_message(error)), data, text)
            return
        self.note(self.refused, ("written",), data, text)
        again = self.cls()
        ok, error = self.guarded("decode of a built value", data, again.decode, _SymStream(out.data))
        text = f"{built} gives {out.data.concrete().hex()}"
        self.outputs.setdefault(out.data.concrete(), None)
        if not ok:
            self.note(self.findings, ("decode(encode(v)) is refused", error.path), data, f"{text}: {_sym_message(error)}")
            return
        for path, equal in _sym_differences(built, again, self.name):
            if not run.check(equal, "build"):
                self.note(self.findings, ("decode(encode(v)) != v", _sym_no_index(path)), data, f"{text}, and that gives {again}")
                return

    def explore(self, deadline):
        o = self.options
        solver = z3.Solver()
        solver.set("timeout", o.solver_ms)
        for length in [*builtins.range(o.min_bytes, o.max_bytes + 1)] + [None] * ("build" in o.check):
            search = _SymSearch(self.reached, o.max_steps, o.max_value, solver)
            search.length, search.max_elements = length, o.max_elements
            self.searches.append(search)
            self.execute(search, {}, length)
        open_ = [(s.length, s) for s in self.searches]
        while open_ and time.monotonic() < deadline:
            # half of the time that is left, and of it as much for the built values as for all inputs
            weights = {length: builtins.len(open_) if length is None else 1 for length, _ in open_}
            part = max(0.1, (deadline - time.monotonic()) / (2 * builtins.sum(weights.values())))
            for length, search in open_:
                end = min(deadline, time.monotonic() + part * weights[length])
                while time.monotonic() < end and (values := search.next_input(end)) is not None:
                    self.execute(search, values, length)
            open_ = [(length, s) for length, s in open_ if s.queue]

    def complete_below(self, length):
        """Were all inputs shorter than length looked at?"""
        return self.options.min_bytes == 0 and builtins.all(s.finished() for s in self.searches if s.length is not None and s.length < length)


class _SymEnd(Exception):
    """The run ends here; what it found is noted."""


def _sym_no_index(path):
    return "".join("[]" if part.endswith("]") and part[:-1].isdigit() else part for part in path.replace("[", "\0").replace("]", "]\0").split("\0"))


def _sym_message(error):
    """The text of an error without what differs from input to input."""
    if error.kind == "SHORT_INPUT":
        return "input ends"
    text = builtins.str(error).split(" (at offset")[0]
    return re.sub(r"-?\d+", "N", text) if "length" in text else text


def _sym_functions(value):
    """The fn and the getters of a format, which take no argument."""
    for name, member in builtins.vars(builtins.type(value)).items():
        if name.startswith("__") or name in ("encode", "decode"):
            continue
        if builtins.isinstance(member, builtins.property):
            yield name, lambda name=name: builtins.getattr(value, name)
        elif builtins.callable(member) and not builtins.isinstance(member, builtins.type) and member.__code__.co_argcount == 1:
            yield name, builtins.getattr(value, name)


def _sym_copy(v, leaf=lambda v, path: v, path=""):
    """A copy of an object, with leaf(value, path) in the place of each value of the input."""
    if _sym_is(v):
        return leaf(v, path)
    if builtins.isinstance(v, list):
        return builtins.type(v)(_sym_copy(e, leaf, f"{path}[{i}]") for i, e in builtins.enumerate(v))
    if not builtins.hasattr(v, "__dict__") or builtins.isinstance(v, enum.Enum):
        return v
    r = v.__class__.__new__(v.__class__)
    for name, e in v.__dict__.items():
        builtins.setattr(r, name, _sym_copy(e, leaf, f"{path}.{name}"))
    return r


def _sym_fresh(run, v, path):
    """An unknown in the place of a value of the input, of the same range."""
    if v.sort == "f":
        return _sym_fresh_float(run, path, v.args[1] if v.op == "bits2f" else 64, v.c)
    low = -(1 << _sym_width(v.lo, v.hi) - 1) if v.lo < 0 else 0
    r = run.variable(path, _sym_width(v.lo, v.hi), builtins.int(v.c) - low) + low
    return r != 0 if v.sort == "b" else r


def _sym_fresh_float(run, path, size, start):
    floating, integer = {16: (">e", ">H"), 32: (">f", ">I"), 64: (">d", ">Q")}[size]
    bits = run.variable(path, size, builtins.int.from_bytes(struct.pack(floating, start), "big"))
    return _SymStruct.unpack(floating, _SymStruct.pack(integer, bits))[0]


def _sym_new(run, hint, start, path, place, depth):
    """A value of an annotated type with an unknown in each place. start: what a new object has there;
    place: the field in the format, which has many paths."""
    kind = typing.get_origin(hint)
    if kind is Union:
        hints = [h for h in typing.get_args(hint) if h is not builtins.type(None)]
        if _SymInt in hints:  # an enum
            hint = _SymInt
        elif start is None or builtins.len(hints) > 1:  # a union: nothing, or one of its cases
            case = run.choose(path + " (case)", builtins.len(hints) + 1, 0, place + " (case)")
            return None if case == 0 else _sym_new(run, hints[case - 1], None, path, f"{place} (case {case})", depth)
        else:
            hint = hints[0]
    if hint is _SymInt or hint is bool:
        # more bits than the widest field has, and a sign: the checks of encode have something to refuse
        start = builtins.int(start or 0)
        v = run.variable(path, 66, start + (1 << 65)) - (1 << 65)
        return v != 0 if hint is bool else v
    if hint is _SymFloat:
        return _sym_fresh_float(run, path, 64, start or 0.0)
    if hint is _SymBytes or kind is list:
        usual = builtins.len(start) if start is not None else 0
        # as many elements as a new object has comes first, then the small numbers
        count = run.choose(path + " (length)", max(usual, run.search.max_elements) + 1, usual, place + " (length)")
        if hint is _SymBytes:
            return _SymBytes(run.variable(f"{path}[{i}]", 8) for i in builtins.range(count))
        old = list(start or ())
        return [_sym_new(run, typing.get_args(hint)[0], old[i] if i < usual else None, f"{path}[{i}]", place + "[]", depth) for i in builtins.range(count)]
    if not dataclasses.is_dataclass(hint):
        raise _SymUnknown(f"no value of the type {hint} can be made")
    if depth == 0:
        raise _SymUnknown("a built value has too many formats inside each other")
    value = hint()
    for name, inner in typing.get_type_hints(hint, _SymV.formats, builtins.vars(hint)).items():
        builtins.setattr(value, name, _sym_new(run, inner, builtins.getattr(value, name), f"{path}.{name}", f"{hint.__name__}.{name}", depth - 1))
    return value


def _sym_differences(a, b, path):
    """(path, are they equal) of each value in two objects."""
    if builtins.isinstance(a, list) and builtins.isinstance(b, list):
        if builtins.len(a) != builtins.len(b):
            yield path + " (length)", False
            return
        if builtins.isinstance(a, _SymBytes):
            yield path, a == b
            return
        for i, (x, y) in builtins.enumerate(builtins.zip(a, b)):
            yield from _sym_differences(x, y, f"{path}[{i}]")
    elif builtins.hasattr(a, "__dict__") and not _sym_is(a) and not builtins.isinstance(a, enum.Enum):
        if a.__class__ is not b.__class__:
            # a case of a union that the other values do not select is not written, and a case without fields is not read
            if b is not None and builtins.getattr(b, "__dict__", True):
                yield path, False
            return
        for name, x in a.__dict__.items():
            yield from _sym_differences(x, b.__dict__.get(name), f"{path}.{name}")
    elif builtins.any(builtins.isinstance(v, builtins.float) or (_sym_is(v) and v.sort == "f") for v in (a, b)):
        if _sym_is(b) and b.op == "bits2f" and b.args[1] < 64:  # the field is narrower than a float of Python
            code = {16: ">e", 32: ">f"}[b.args[1]]
            a = _SymStruct.unpack(code, _SymStruct.pack(code, a))[0]
        yield path, _sym_not(_sym_all((_sym_not(a == b), _sym_not(_sym_all((a != a, b != b))))))
    else:
        yield path, a == b


def _sym_verify(module, name, data):
    """Runs one input with formulas and lets z3 compute each of them: (the object, the bytes of encode, what is wrong)."""
    search = _SymSearch({}, 1 << 62, 1 << 62, 0)
    run = _SymV.run = _SymRun(search, {(n, 8): b for n, b in builtins.enumerate(data)})
    value, out = builtins.getattr(module, name)(), _SymStream()
    value.decode(_SymStream([run.variable(n, 8) for n in builtins.range(builtins.len(data))]))
    decoded = builtins.str(value)
    value.encode(out)
    formulas, node = [b for b in out.data if _sym_is(b)], run.node
    while node.formula is not None:
        formulas.append(node.formula)
        node = node.parent
    if z3 is None:
        return decoded, out.data.concrete(), None
    wrong = [_sym_term(v) != (v.c if v.sort == "b" else _sym_bitvector(v.c, _sym_width(v.lo, v.hi))) for v in formulas]
    bad = None
    if wrong:
        solver = z3.Solver()
        for n, b in builtins.enumerate(data):
            solver.add(z3.BitVec(f"x{n}", 8) == b)
        solver.add(z3.Or(*wrong))
        if solver.check() != z3.unsat:
            bad = f"a formula of {builtins.len(wrong)} does not have the value of the run"
    return decoded, out.data.concrete(), bad


def _sym_roots(module):
    """The formats that no other format has as a field."""
    formats = {n: c for n, c in builtins.vars(module).items() if dataclasses.is_dataclass(c) and builtins.hasattr(c, "decode") and builtins.hasattr(c, "encode")}
    used = set()
    def look(c, top):
        for t in builtins.getattr(c, "__annotations__", {}).values():
            used.update(w for w in "".join(ch if ch.isalnum() or ch == "_" else " " for ch in builtins.str(t)).split() if w != top)
        for inner in builtins.vars(c).values():
            if builtins.isinstance(inner, builtins.type):
                look(inner, top)
    for n, c in formats.items():
        look(c, n)
    return [n for n in formats if n not in used] or list(formats)


def _sym_plain(name, data):
    """How the decoder above, without formulas, ends."""
    try:
        builtins.getattr(sys.modules[__name__], name)().decode(io.BytesIO(data))
    except BgnError as e:
        return ("refused", e.kind, e.path)
    return ("decoded",)


def _sym_report(formats, sites, out):
    """Prints what was found; a list of the inputs with the reason for each."""
    inputs = []
    for f in formats:
        unfinished = [s.length for s in f.searches if not s.finished() and s.length is not None]
        complete = "all paths" if not unfinished else f"not all paths: what is not found for the lengths {_sym_ranges(unfinished)} is unknown"
        print(f"format {f.name}: {f.runs} runs, inputs of {f.options.min_bytes} to {f.options.max_bytes} bytes, {complete}")
        for key, (data, _) in f.outcomes.items():
            plain = key if data is None else _sym_plain(f.name, data)
            if key[0] != "gave up" and data is not None and plain != (key[:3] if key[0] == "refused" else key):
                f.findings[("internal error", "the plain decoder does not agree")] = (data, f"{plain}, {key}")
        if "build" in f.options.check:
            complete = "all paths" if f.searches[-1].finished() else "not all paths: what is not found is unknown"
            print(f"  values built with up to {f.options.max_elements} elements in an array: {complete}; what encode does with them:")
            for key, (_, detail) in f.refused.items():
                print(f"    {'writes it' if key[0] == 'written' else f'{key[0]}: {key[2]}'}: {_sym_cut(detail)}")
        def show(data, what, detail=""):
            if data is None:
                print(f"  (a built value)  {what}{': ' + _sym_cut(detail) if detail else ''}")
                inputs.append({"format": f.name, "input": None, "reason": what, "detail": detail, "shortest": False})
                return
            shortest = f.complete_below(builtins.len(data))
            print(f"  {data.hex() or '(empty)'}  {what}{': ' + _sym_cut(detail) if detail else ''}{'' if shortest else '  [a shorter one can exist]'}")
            inputs.append({"format": f.name, "input": data.hex(), "reason": what, "detail": detail, "shortest": shortest})
        for key, (data, detail) in f.outcomes.items():
            what = {"decoded": "decode succeeds", "gave up": "gave up: " + key[-1]}.get(key[0]) or f"{key[1]}: {key[3]}"
            show(data, what, detail)
            if key[0] == "decoded" and data:
                inputs.append({"format": f.name, "input": data[:-1].hex(), "reason": "one byte less than what decode needs", "detail": "", "shortest": False})
        for (site, outcome), (data, _) in sorted(f.reached.items(), key=lambda e: e[0]):
            show(data, f"{sites[site]} is {sites[site].names[outcome]}")
        checks = {k: builtins.sum(s.checks[k] for s in f.searches) for k in ("proved", "failed", "unknown")}
        if f.options.check:
            print(f"  checks ({', '.join(f.options.check)}): {checks['proved']} paths proved, {checks['unknown']} unknown, {builtins.len(f.findings)} kinds of failure")
        for key, (data, detail) in f.findings.items():
            show(data, "FAILURE " + ": ".join(key), detail)
    reached = {k for f in formats for k in f.reached}
    total = {(n, o) for n, s in builtins.enumerate(sites) for o in builtins.range(builtins.len(s.names))}
    part = {}
    for kind in ("decode", "encode", "other"):
        here = {k for k in total if (sites[k[0]].function.rsplit(".", 1)[-1] if sites[k[0]].function.rsplit(".", 1)[-1] in ("decode", "encode") else "other") == kind}
        part[kind] = (builtins.len(here & reached), builtins.len(here))
        if here:
            print(f"branches in {kind}: {part[kind][0]} of {part[kind][1]} reached ({100 * part[kind][0] // part[kind][1]}%)")
        for data in f.outputs:
            inputs.append({"format": f.name, "input": data.hex(), "reason": "a built value", "detail": "", "shortest": False})
    complete = builtins.all(s.finished() for f in formats for s in f.searches)
    if total - reached:
        print("not reached" + (" by any of these inputs and values:" if complete else ", unknown if it can be (not all paths were followed):"))
    for n, o in sorted(total - reached):
        print(f"  {sites[n]} is {sites[n].names[o]} (line {sites[n].line})")
    if out:
        os.makedirs(out, exist_ok=True)
        seen = {}
        for e in inputs:
            if e["input"] is None:
                continue
            e["file"] = seen.setdefault((e["format"], e["input"]), f"{e['format']}_{builtins.len(seen)}.bin")
            with open(os.path.join(out, e["file"]), "wb") as file:
                file.write(builtins.bytes.fromhex(e["input"]))
        with open(os.path.join(out, "index.json"), "w", encoding="utf-8") as file:
            json.dump({"inputs": inputs, "branches": part, "complete": complete, "runs": builtins.sum(f.runs for f in formats)}, file, indent=1)


def _sym_cut(text):
    return text if builtins.len(text) <= 300 else text[:300] + "..."


def _sym_ranges(numbers):
    parts = []
    for n in numbers:
        if parts and parts[-1][1] == n - 1:
            parts[-1][1] = n
        else:
            parts.append([n, n])
    return ", ".join(f"{a}" if a == b else f"{a}-{b}" for a, b in parts)


def _sym_main():
    parser = argparse.ArgumentParser(description="Finds an input for each branch of the formats in this file, and checks properties of them, with z3.")
    parser.add_argument("format", nargs="*", help="the formats to explore (default: those that are no field of another one)")
    parser.add_argument("--min-bytes", type=builtins.int, default=0)
    parser.add_argument("--max-bytes", type=builtins.int, default=32, help="the longest input (default: 32)")
    parser.add_argument("--time", type=builtins.float, default=20, help="seconds for each format (default: 20)")
    parser.add_argument("--check", default="", help="comma separated: roundtrip (encode(decode(x)) == x), build (decode(encode(v)) == v), fn (no fn fails)")
    parser.add_argument("--out", help="a directory for the inputs, with index.json")
    parser.add_argument("--max-steps", type=builtins.int, default=20000, help="decisions in one run")
    parser.add_argument("--max-value", type=builtins.int, default=4096, help="the largest count, index or offset that is followed")
    parser.add_argument("--max-elements", type=builtins.int, default=3, help="the most elements of an array in a built value")
    parser.add_argument("--max-depth", type=builtins.int, default=6, help="formats inside each other in a built value")
    parser.add_argument("--solver-ms", type=builtins.int, default=2000, help="milliseconds for one question to z3")
    parser.add_argument("--verify", help="only run this file with the format, and compare each formula with the value in the run")
    options = parser.parse_args()
    if z3 is None and not options.verify:
        parser.error("z3 is not installed: pip install z3-solver")
    options.check = [c for c in options.check.split(",") if c]
    if set(options.check) - {"roundtrip", "build", "fn"}:
        parser.error("--check has roundtrip, build and fn")
    module, sites = _sym_load()
    names = options.format or _sym_roots(module)
    if options.verify:
        with open(options.verify, "rb") as f:
            decoded, data, bad = _sym_verify(module, names[0], f.read())
        print(decoded)
        print(data.hex())
        if z3 is None:
            print("z3 is not installed: the formulas were not compared")
        sys.exit(f"error: {bad}" if bad else 0)
    formats = []
    for name in names:
        formats.append(_SymFormat(name, module, sites, options))
        formats[-1].explore(time.monotonic() + options.time)
    _sym_report(formats, sites, options.out)
    sys.exit(1 if builtins.any(f.findings for f in formats) else 0)


if __name__ == "__main__":
    _sym_main()
)PYTHON";
}  // namespace ebm2z3
