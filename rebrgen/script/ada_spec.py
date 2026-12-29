"""Reads the declarations of a package that ebm2ada wrote. Ada has no reflection: the tests write
their code from these (test/cross_language/run.py, script/unictest_accessor.py)."""

import collections
import re

RECORD = re.compile(r"^    type (\w+)( \(Kind : Bgn\.U16 := 0\))? is (?:null record;|record\n(.*?)^    end record;)", re.M | re.S)
COMPONENT = re.compile(r"^ +(\w+) : ([\w.]+)(?: := .*)?;$", re.M)
FUNCTION = re.compile(r"^    (function|procedure) (\w+)(?: \(([^)]*)\))?(?: return ([\w.]+))?", re.M)


class Spec:
    """The types and functions of the package. The names of its own types have no prefix in the tables."""

    def __init__(self, text, package="Format"):
        self.name = package
        spec = text[text.index(f"\npackage {package}\n"):text.index(f"\nend {package};")]
        self.records, self.unions = {}, {}  # name -> [(component, type)]
        for m in RECORD.finditer(spec):
            (self.unions if m[2] else self.records)[m[1]] = COMPONENT.findall(m[3] or "")
        self.enums = {m[1]: m[2] for m in re.finditer(r"^    type (\w+) is new (Bgn\.\w+);", spec, re.M)}
        self.arrays = {m[1]: m[2] for m in re.finditer(r"^    type (\w+) is array \(.*?\) of ([\w.]+);", spec, re.M)}
        self.arrays |= {m[1]: "Bgn.U8" for m in re.finditer(r"^    subtype (\w+) is Bgn\.Bytes", spec, re.M)}
        self.vectors = {m[1] + ".Vector": m[2] for m in re.finditer(r"^    package (\w+) is new Bgn\.\w+ \(([\w.]+)\);", spec, re.M)}
        self.vectors["Bgn.Byte_Vector"] = "Bgn.U8"
        # the vectors of a type that has values of itself
        self.recursive = {m[1] + ".Vector": m[2] for m in re.finditer(
            r"^    package (\w+) is\n.*?function Element \(V : Vector; Index : Bgn\.U64\) return ([\w.]+);", spec, re.M | re.S)}
        self.vectors |= self.recursive
        # a field of one value of such a type
        self.vectors |= {name.removesuffix("Vector") + "Box": of for name, of in self.recursive.items()}
        # (type of Self, name) -> ([(parameter, mode, type)] after Self, type of the result or None)
        self.functions = {}
        for m in FUNCTION.finditer(spec):
            params = []
            for p in filter(None, (m[3] or "").split("; ")):
                name, rest = p.split(" : ", 1)
                mode, _, type_ = rest.rpartition(" ")
                params.append((name, mode or "in", self.bare(type_)))
            if params and params[0][0] == "Self":
                self.functions[params[0][2], m[2]] = (params[1:], m[4] and self.bare(m[4]))
        self.getters = collections.defaultdict(list)  # type -> [(name, type, has a Has_)]
        self.unread = set()  # the types with a getter that needs more than Self
        for (owner, name), (params, result) in self.functions.items():
            if name.startswith("Get_") and result:
                if params:
                    self.unread.add(owner)
                else:
                    self.getters[owner].append((name[4:], result, (owner, "Has_" + name[4:]) in self.functions))
        self.codecs = {owner for (owner, name) in self.functions if name == "Decode"}

    def bare(self, name):
        return name.removeprefix(self.name + ".")

    def qualified(self, type_):
        type_ = self.bare(type_)
        return type_ if type_.startswith("Bgn.") or type_ == "Boolean" else f"{self.name}.{type_}"

    def vector_package(self, type_):
        return "Bgn.Byte_Vectors" if type_ == "Bgn.Byte_Vector" else self.qualified(type_).removesuffix(".Vector").removesuffix(".Box")
