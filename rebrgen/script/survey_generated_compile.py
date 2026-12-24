#!/usr/bin/env python3
"""Survey which formats give generated code that does not compile, and why.

Every ``.bgn`` in ``../example/`` and ``src/test/`` goes through ebmgen and each
language generator, and the output through the compiler of the language. unictest
does this only for the formats that have wire data. The compile errors are sorted
into causes (``CAUSES`` below), as one cause usually breaks many formats.

``test/survey/`` holds a minimal ``.bgn`` for each cause. ``--minimal`` runs these
instead of the real formats, which is a quick check of a fix. It also runs every
generator, not only the languages above, on the ones in ``MUST_BE_REFUSED``.

What the numbers do not say:

- javac and zig stop at the first phase with an error. Fixing one can uncover others.
- C and C++ are checked for syntax and types, not linked.
- Python and Ruby are checked for syntax only. An undefined name is an error only
  when it runs, and is not counted.
- Rust is checked with ``rustc --emit=metadata`` (types and borrows, no code), once for
  each option set of ebm2rust. A syntax error stops rustc before the types are checked,
  so the errors behind it are not seen. tokio, which the async code uses, is built once
  with cargo for all formats.
- Code that compiles can still be wrong.

The result is written to ``save/_survey_compile/<name>/result.json``, with the
generated code next to it. At most ``-j`` compilers run at a time, and the survey
stops if the disk gets full.

Usage::

    python script/survey_generated_compile.py                   # all languages
    python script/survey_generated_compile.py --lang zig --lang c
    python script/survey_generated_compile.py --lang rust --lang rust-zero-copy
    python script/survey_generated_compile.py --minimal         # test/survey/ only
    python script/survey_generated_compile.py --name after --compare before
    python script/survey_generated_compile.py --name after --report-only -v
    python script/survey_generated_compile.py -j 6              # change the worker count
"""

import argparse
import collections
import concurrent.futures
import glob
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "save", "_survey_compile")
MINIMAL = os.path.join(ROOT, "test", "survey")
MIN_FREE_BYTES = 3 << 30

# language -> name of the generated file (javac wants the name of the class)
LANGS = {
    "java": "BgnGenerated.java",
    "csharp": "gen.cs",
    "zig": "gen.zig",
    "cpp": "gen.hpp",
    "c": "gen.h",
    "python": "gen.py",
    "ruby": "gen.rb",
    "rust": "gen.rs",
    "rust-async": "gen.rs",
    "rust-zero-copy": "gen.rs",
    "rust-async-zero-copy": "gen.rs",
}
# language -> (generator, its options), if not ebm2<language> without options.
# The option sets of ebm2rust are those of its unictest_runner.json.
GENERATORS = {
    "rust": ("ebm2rust", []),
    "rust-async": ("ebm2rust", ["--async"]),
    "rust-zero-copy": ("ebm2rust", ["--zero-copy"]),
    "rust-async-zero-copy": ("ebm2rust", ["--async", "--zero-copy"]),
}
RUST = [lang for lang in LANGS if lang.startswith("rust")]

# Minimal formats without a defined meaning. Every generator has to refuse them, also one
# that does not use the common hooks.
MUST_BE_REFUSED = ["minimal/array_max_length", "minimal/array_min_length"]
# These draw the format or dump the EBM, and generate no code.
NOT_CODE = {"ebm2ascii", "ebm2json"}

ENV = dict(os.environ, DOTNET_CLI_TELEMETRY_OPTOUT="1")
ENV["LD_LIBRARY_PATH"] = os.pathsep.join(
    [os.path.join(ROOT, "..", "tool"), os.path.join(ROOT, "tool"), ENV.get("LD_LIBRARY_PATH", "")]
)

# (cause, languages, pattern of the message, pattern of the generated line). The first
# match counts. The names in parentheses are the formats in test/survey/.
ANY = ""
RS = " ".join(RUST)
CAUSES = [
    # ---- rust: the message starts with the code of the error, as `E0308 mismatched types`
    # a state no format uses is left where it is declared (state_custom_codec)
    ("state not used by a format", RS, r"visibility `pub` is not followed by an item|^expected item", r"^pub \w+: [A-Z]"),
    # (top_level_expr, for_top)
    ("statement outside of a format", RS, r"visibility `pub` is not followed by an item|^expected item", ANY),
    # (ident_emoji)
    ("name not allowed: characters", RS, r"identifiers cannot contain", ANY),
    # (kw_yield)
    ("name not allowed: reserved", RS, r"reserved keyword", ANY),
    # (fn_return_untyped)
    ("fn without a return type", RS, r"^E0605 .* as `\(\)`", ANY),
    # (neg_const)
    ("negative constant", RS, r"^E0600 cannot apply unary operator `-`", ANY),
    # (enum_alias)
    ("enum member named by another", RS, r"^E0425", r"^pub const \w+:Self = Self\(\w+\);"),
    # (vec2_float)
    ("vector of float", RS, r"^E0308 mismatched types: expected `(Vec<|Cow<'_, \[)f(32|64)", ANY),
    ("f16 is unstable", RS, r"^E0658 the type `f16`", ANY),
    # pushed to a vector and used after (loop_push_then_use)
    ("value used after it is pushed", RS, r"^E0382 (use|borrow) of moved value", ANY),
    # a struct that is not Copy (state_struct_local, fn_struct_arg)
    ("struct moved into a local", RS, r"^E0507 cannot move out of", r"^let "),
    ("struct moved into an argument", RS, r"^E0507 cannot move out of", ANY),
    # the reader that looks for a terminator cannot seek (peek_then_remaining)
    ("seek through the terminator reader", RS, r"BrgenPeekReader.*Seek", ANY),
    # the mask of an enum in a bit field (enum_bits_getter)
    ("literal cast as an enum to an integer", RS, r"^E0277 the trait bound `u\d+: From<i32>`", ANY),
    # (src/test/recursive)
    ("recursive struct", RS, r"^E0594", ANY),
    # zero-copy (fn_struct_arg)
    ("lifetime of a struct parameter", RS, r"^E0261 use of undeclared lifetime", ANY),
    # ---- other languages
    # `x` with another type in each branch: its property converts arrays and structs
    # like integers (cast_union_property*)
    ("union property cast", "zig", r"expected integer or vector",
     r"return @as\(Variant\d+|self\.tmp\d+(\.tmp\d+)*\.\w+ = @as\((\[|std\.Array|[A-Z])"),
    ("union property cast", "ruby", ANY, r"= [\w:]*\[\d*\]\(tmp\d+\)"),
    ("union property cast", "c", ANY, r"\(Union\d+\)\{|MEMCPY\(\(\*self\)\.tmp\d+.*tmp\d+\.value"),
    ("union property cast", "cpp",
     r"no matching conversion|static assertion|no matching function for call to .(get|make)|std::get|__variant|_Types", ANY),
    # <[]u8>(x) (octets_cast_index, cast_array_to_param)
    ("cast to byte array", "ruby", ANY, r"\[\]\((self|tmp)"),
    ("cast to byte array", "zig", r"found .array_list", ANY),
    ("cast to byte array", "c", r"used type 'uint8_t_vector'", ANY),
    # (bytes_eq_string*, bytes_if_string)
    ("bytes == string", "cpp", r"invalid operands .*(array|vector).*(const char|char\[)", ANY),
    ("bytes == string", "java", r"incomparable types: byte\[\]", ANY),
    ("bytes == string", "csharp", r"CS0019", ANY),
    ("bytes == string", "c", r"invalid operands .*'uint8_t_vector' and 'char", ANY),
    # (state_nested_free)
    ("X_free_impl undefined", "c", r"undeclared function '\w+_free_impl'", ANY),
    # (function_before_use)
    ("function used before its definition", "c", r"call to undeclared function", ANY),
    ("function used before its definition", "cpp", r"undeclared identifier", r"^(?!\w+\.\w+ = ).*\w+\("),
    # (recursive_*)
    ("recursive struct", "cpp", r"std::shared_ptr<|no viable overloaded '='", ANY),
    ("recursive struct", "zig", r"depends on itself", ANY),
    # (enum_vec_elem, recursive_vec)
    ("T{} as a default", "c", r"unexpected type name|expected ';' at end", r"\{\};"),
    # (enum_alias)
    ("enum member named by another", "c zig", r"undeclared identifier", r"^\s*\w+ = \w+,$"),
    # (enum_range_value)
    ("range as an enum value", "java csharp zig cpp c python", ANY,
     r"^\s*(public static (final|readonly) \w+ )?\w+ = *(,|;|$|unchecked\(\(uint\) \(\)\))"),
    # (inline_format*)
    ("inline format not declared", "java csharp", r"cannot find symbol symbol: +class|CS0246", ANY),
    ("inline format not declared", "zig", r"undeclared identifier", r"^\s*(@\")?\w+\"?: \w+ = \.\{\}"),
    # (const_struct_len*)
    ("local constant used in a setter", "java csharp zig cpp c", r"cannot find symbol symbol: +variable|CS0103|undeclared identifier",
     r"^\w+\.\w+ = "),
    # (array_min_length, array_max_length)
    ("[a..] / [..b] as a length", "java csharp zig cpp c", ANY,
     r"\(+u?long\) *\(+(u?long)?\)? ?\(+\)|\(size_t\)[,)]|@intCast\(\)|size_t\(\)"),
    # (fn_return_untyped)
    ("fn without a return type", "java csharp zig ruby", ANY,
     r"return (nil\()?.*(this\.value_?;|self\.value\))|void, @intCast"),
    # (user_setter_name)
    ("setter without a type", "cpp", r"type specifier is required", r"set_"),
    ("fn without a return type", "cpp", r"type specifier is required", ANY),
    # (string_escape*, hex_escape_c*)
    ("escape in a string", "java csharp zig c cpp", r"escape", ANY),
    ("escape in a string", "java", ANY, r"\\x[0-9a-f]"),
    # (enum with a value that needs more bits than the enum has)
    ("enum value too wide", "zig", r"cannot represent integer", ANY),
    # (ident_*)
    ("name not allowed: characters", "java csharp zig cpp c python ruby",
     r"invalid bytes|[Uu]nexpected character|illegal character|invalid character", ANY),
    ("name not allowed: characters", "java csharp zig cpp c python ruby", ANY, r"[^\x00-\x7f]"),
    # (empty_format, fixed_only_format, const_unused_in_format)
    ("unused parameter or constant", "zig", r"unused (function parameter|local constant)", ANY),
    # (shadow_format)
    ("local name shadows a declaration", "zig", r"shadows", ANY),
    # (match_enum_cast, cast_struct_int)
    ("@intCast of an enum or struct", "zig", r"expected integer or vector", ANY),
    # (bitnot_msb)
    ("~0 of a constant", "zig", r"bitwise not", ANY),
    ("conversion from a nullable", "csharp", r"CS0266", ANY),
    # (neg_const)
    ("negative constant", "csharp", r"CS0221", ANY),
    # (local_in_enclosing_scope)
    ("local named like one of an enclosing scope", "csharp", r"CS0136", ANY),
    # (user_getter_name)
    ("name of an accessor used twice", "csharp", r"CS0111", ANY),
    ("name of an accessor used twice", "cpp", r"did you mean to use '->'|requires pointer operand", ANY),
    # (cast_same_struct)
    ("cast of a struct to its own type", "c", r"used type '\w+' \(aka 'struct", ANY),
    # a vector of vectors before the vector that is its element (vec2_float)
    ("vector of vectors before its element", "c", r"unknown type name '\w+_vector'", ANY),
    # (kw_*)
    ("name not allowed: reserved", "java csharp zig cpp c python",
     r"expected identifier|function specifier|storage class|cannot combine|long type-name|invalid syntax", ANY),
    ("name not allowed: reserved", "ruby", ANY, r"^\s*(END|BEGIN) = "),
    # (ident_lower_format)
    ("name not allowed: lower case class", "ruby", ANY, r"^\s*(class|module) [a-z]"),
    # (const_in_format)
    ("constant assigned in a method", "ruby", ANY, r"^\s*[A-Z]\w* = "),
]
# statements outside of a format, which end up in the middle of a class
# (top_level_expr, for_top)
TOP_LEVEL = re.compile(r"^\s*(if|while|for)\b|^\s*\w+( = .*)?$|^\s*\(")


def run(cmd, timeout=120, cwd=None):
    try:
        return subprocess.run(
            cmd, capture_output=True, text=True, encoding="utf-8", errors="replace",
            timeout=timeout, cwd=cwd, env=ENV,
        )
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(cmd, 124, "", "timeout after {}s".format(timeout))


def check_disk():
    if shutil.disk_usage(OUT).free < MIN_FREE_BYTES:
        sys.exit("less than {} GB of disk are free: stopped".format(MIN_FREE_BYTES >> 30))


def first_error(r):
    lines = (r.stderr + r.stdout).strip().splitlines() or ["exit {}".format(r.returncode)]
    return next((line for line in lines if "error" in line.lower()), lines[0])[:300]


def sources(minimal):
    """name -> path. The name says where it is: example/dns, test/recursive."""
    dirs = [(MINIMAL, "minimal")] if minimal else [
        (os.path.join(ROOT, "..", "example"), "example"),
        (os.path.join(ROOT, "src", "test"), "test"),
    ]
    out = {}
    for base, tag in dirs:
        for f in sorted(glob.glob(os.path.join(base, "**", "*.bgn"), recursive=True)):
            out[tag + "/" + os.path.relpath(f, base).replace(os.sep, "/")[:-4]] = f
    return out


class Survey:
    def __init__(self, name, workers):
        self.dir = os.path.join(OUT, name)
        self.workers = workers
        os.makedirs(self.dir, exist_ok=True)

    def each(self, fn, items):
        """{item: fn(item)}"""
        items = list(items)
        with concurrent.futures.ThreadPoolExecutor(max_workers=self.workers) as ex:
            return dict(zip(items, ex.map(fn, items)))

    def ebm(self, name):
        return os.path.join(self.dir, "ebm", name.replace("/", "__") + ".ebm")

    def generated(self, lang, name):
        return os.path.join(self.dir, lang, name.replace("/", "__"), LANGS[lang])

    def convert(self, found):
        """The formats ebmgen refuses, with its error."""
        os.makedirs(os.path.join(self.dir, "ebm"), exist_ok=True)

        def one(name):
            if os.path.exists(self.ebm(name)):
                os.remove(self.ebm(name))
            r = run([os.path.join(ROOT, "tool", "ebmgen"), "-i", found[name], "-o", self.ebm(name)])
            return None if r.returncode == 0 and os.path.exists(self.ebm(name)) else first_error(r)

        return {n: e for n, e in self.each(one, found).items() if e is not None}

    def generate(self, lang, names):
        def one(name):
            generator, options = GENERATORS.get(lang, ("ebm2" + lang, []))
            r = run([os.path.join(ROOT, "tool", generator), "-i", self.ebm(name), *options])
            if r.returncode != 0:
                return first_error(r)
            path = self.generated(lang, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w", encoding="utf-8") as f:
                f.write(r.stdout)
            return None

        return self.each(one, names)

    def accepted(self, names):
        """{name: the generators that give output for it}, for the names that all have to refuse"""
        generators = sorted(
            g for g in map(os.path.basename, glob.glob(os.path.join(ROOT, "src", "ebm[ci][gp]", "ebm2*")))
            if g not in NOT_CODE and os.path.exists(os.path.join(ROOT, "tool", g))
        )

        def gives_output(item):
            name, generator = item
            entry = ["--entry-point", "M"] if generator == "ebm2rmw" else []
            return run([os.path.join(ROOT, "tool", generator), "-i", self.ebm(name), *entry]).returncode == 0

        done = self.each(gives_output, [(n, g) for n in names for g in generators])
        return {n: [g for g in generators if done[n, g]] for n in names}

    # ---- compilers: {name: [(line number, message)]}

    JAVA = """
import java.nio.file.*;
import java.util.*;
import javax.tools.*;
public class Survey {
    public static void main(String[] args) throws Exception {
        var out = new java.io.PrintStream(System.out, true, "UTF-8");
        JavaCompiler compiler = ToolProvider.getSystemJavaCompiler();
        for (String file : Files.readAllLines(Path.of(args[0]))) {
            var found = new DiagnosticCollector<JavaFileObject>();
            Path classes = Files.createTempDirectory(Path.of(args[1]), "classes");
            try (var files = compiler.getStandardFileManager(null, Locale.ENGLISH, null)) {
                compiler.getTask(null, files, found, List.of("-d", classes.toString(), "-Xmaxerrs", "10000"),
                                 null, files.getJavaFileObjects(file)).call();
            }
            try (var made = Files.walk(classes)) {
                made.sorted(Comparator.reverseOrder()).forEach(p -> p.toFile().delete());
            }
            out.println("F\\t" + file);
            for (var d : found.getDiagnostics()) {
                if (d.getKind() == Diagnostic.Kind.ERROR) {
                    out.println("E\\t" + d.getLineNumber() + "\\t" + d.getMessage(Locale.ENGLISH).replaceAll("\\\\s+", " "));
                }
            }
        }
    }
}
"""

    def java(self, names):
        """In one process for each worker: starting javac takes longer than compiling."""
        tool = os.path.join(self.dir, "java_survey")
        os.makedirs(os.path.join(tool, "tmp"), exist_ok=True)
        with open(os.path.join(tool, "Survey.java"), "w", encoding="utf-8") as f:
            f.write(self.JAVA)
        r = run(["javac", "-d", tool, os.path.join(tool, "Survey.java")])
        if r.returncode != 0:
            sys.exit("cannot compile the java survey: " + r.stderr)
        by_path = {self.generated("java", n): n for n in names}

        def part(i):
            listing = os.path.join(tool, "files{}".format(i))
            with open(listing, "w", encoding="utf-8") as f:
                f.write("".join(p + "\n" for p in list(by_path)[i :: self.workers]))
            return run(["java", "-cp", tool, "Survey", listing, os.path.join(tool, "tmp")], timeout=1800)

        out = {}
        for r in self.each(part, range(self.workers)).values():
            errors = None
            for line in r.stdout.splitlines():
                kind, *rest = line.split("\t", 2)
                if kind == "F":
                    errors = out[by_path[rest[0]]] = []
                elif kind == "E":
                    errors.append((int(rest[0]), rest[1]))
        missing = set(names) - set(out)
        if missing:
            sys.exit("the java survey stopped in front of {}: {}".format(sorted(missing)[0], r.stderr[-500:]))
        return out

    def csharp(self, names):
        # the compiler of the SDK itself: `dotnet build` takes several times as long
        dotnet = shutil.which("dotnet") or sys.exit("dotnet not found")
        root = ENV.get("DOTNET_ROOT", "")
        sdk = next((line for line in run([dotnet, "--list-sdks"]).stdout.splitlines()[::-1]), "")
        found = re.match(r"(\S+) \[(.*)\]", sdk)
        if not found:
            sys.exit("no .NET SDK found")
        root = os.path.dirname(found.group(2))
        csc = os.path.join(found.group(2), found.group(1), "Roslyn", "bincore", "csc.dll")
        refs = sorted(glob.glob(os.path.join(root, "packs", "Microsoft.NETCore.App.Ref", "*", "ref", "*", "*.dll")))
        os.makedirs(os.path.join(self.dir, "csharp"), exist_ok=True)
        args = os.path.join(self.dir, "csharp", "refs.rsp")
        with open(args, "w", encoding="utf-8") as f:
            f.write("".join('-r:"{}"\n'.format(p) for p in refs))

        def one(name):
            path = self.generated("csharp", name)
            dll = os.path.join(os.path.dirname(path), "out.dll")
            r = run([dotnet, "exec", csc, "-nologo", "-noconfig", "-nostdlib", "-t:library", "-warn:0", "-utf8output",
                     "@" + args, "-out:" + dll, path])
            if os.path.exists(dll):
                os.remove(dll)
            return self.parse(r, r"\((\d+),\d+\): error (.*)$")

        return self.each(one, names)

    # zig analyzes only what is used: use every declaration
    ZIG = """const std = @import("std");
const gen = @import("gen.zig");
fn use(comptime T: type) void {
    inline for (comptime std.meta.declarations(T)) |decl| {
        const v = @field(T, decl.name);
        if (@TypeOf(v) == type) {
            switch (@typeInfo(v)) {
                .@"struct", .@"enum", .@"union" => {
                    _ = @as(v, undefined);
                    use(v);
                },
                else => {},
            }
        } else {
            _ = &v;
        }
    }
}
test {
    @setEvalBranchQuota(1000000);
    comptime use(gen);
}
"""

    def zig(self, names):
        def one(name):
            cwd = os.path.dirname(self.generated("zig", name))
            with open(os.path.join(cwd, "use.zig"), "w", encoding="utf-8") as f:
                f.write(self.ZIG)
            r = run(["zig", "test", "use.zig", "-fno-emit-bin"], cwd=cwd)
            return self.parse(r, r"^gen\.zig:(\d+):\d+: error: (.*)$")

        return self.each(one, names)

    def clang(self, lang, compiler, flags, prelude):
        def one(name):
            path = self.generated(lang, name)
            main = os.path.join(os.path.dirname(path), "main." + ("cpp" if lang == "cpp" else "c"))
            with open(main, "w", encoding="utf-8") as f:
                f.write(prelude + '#include "{}"\n'.format(LANGS[lang]))
            r = run([compiler, "-fsyntax-only", "-w", "-ferror-limit=0", "-fno-caret-diagnostics", *flags, main])
            return self.parse(r, r"^[^:]*(?::\\[^:]*)?:(\d+):\d+: (?:fatal )?error: (.*)$")

        return one

    def cpp(self, names):
        with open(os.path.join(ROOT, "build_config.json"), encoding="utf-8") as f:
            futils = os.path.join(ROOT, json.load(f)["FUTILS_DIR"])
        flags = ["-std=c++20", "-I" + os.path.join(futils, "src", "include")]
        return self.each(self.clang("cpp", "clang++", flags, ""), names)

    def c(self, names):
        # what a user has to define, as unictest.py of ebm2c does
        prelude = "".join("#include <{}.h>\n".format(h) for h in ("stdio", "stdlib", "string", "stdbool"))
        prelude += "#define EBM_FUNCTION_PROLOGUE() do {} while (0)\n#define EBM_FUNCTION_EPILOGUE() do {} while (0)\n"
        return self.each(self.clang("c", "clang", [], prelude), names)

    def python(self, names):
        def one(name):
            with open(self.generated("python", name), encoding="utf-8") as f:
                text = f.read()
            try:
                compile(text, LANGS["python"], "exec")
            except SyntaxError as e:
                return [(e.lineno or 0, e.msg)]
            return []

        # a warning about an escape is not an error
        return {n: one(n) for n in names}

    def ruby(self, names):
        def one(name):
            r = run(["ruby", "-c", self.generated("ruby", name)])
            if r.returncode == 0:
                return []
            found = re.findall(r"^ *> *(\d+) \|.*\n(?: *\|)?( *[\^~].*)?$", r.stderr, re.M)
            return [(int(n), m.strip(" ^~") or "syntax error") for n, m in found] or [(0, r.stderr[:300])]

        return self.each(one, names)

    # what unictest.py of ebm2rust puts in Cargo.toml for the async option sets
    RUST_DEPS = """[package]
name = "survey_deps"
version = "0.1.0"
edition = "2021"

[dependencies]
tokio = { version = "1", default-features = false, features = ["rt", "macros", "io-util"] }
"""

    def rust_externs(self):
        """--extern for the crates the generated code uses, built once for all formats"""
        if hasattr(self, "_rust_externs"):
            return self._rust_externs
        deps = os.path.join(self.dir, "rust_deps")
        os.makedirs(os.path.join(deps, "src"), exist_ok=True)
        with open(os.path.join(deps, "Cargo.toml"), "w", encoding="utf-8") as f:
            f.write(self.RUST_DEPS)
        with open(os.path.join(deps, "src", "lib.rs"), "w", encoding="utf-8") as f:
            f.write("pub use tokio;\n")
        r = run(["cargo", "build", "--quiet"], timeout=1800, cwd=deps)
        if r.returncode != 0:
            sys.exit("cannot build the crates of the rust survey: " + (r.stderr + r.stdout)[-1000:])
        lib = os.path.join(deps, "target", "debug", "deps")
        tokio = sorted(glob.glob(os.path.join(lib, "libtokio-*.rlib")), key=os.path.getmtime)
        if not tokio:
            sys.exit("tokio was built, but its rlib is not in " + lib)
        self._rust_externs = ["-L", "dependency=" + lib, "--extern", "tokio=" + tokio[-1]]
        return self._rust_externs

    def rust_check(self, lang, names):
        externs = self.rust_externs()

        def one(name):
            path = self.generated(lang, name)
            out = os.path.join(os.path.dirname(path), "gen.rmeta")
            r = run(["rustc", "--edition", "2021", "--crate-type", "lib", "--crate-name", "gen", "--emit=metadata",
                     "-A", "warnings", "--error-format=short", *externs, "-o", out, LANGS[lang]],
                    cwd=os.path.dirname(path))
            if os.path.exists(out):
                os.remove(out)
            # `gen.rs:12:5: error[E0308]: mismatched types` -> (12, "E0308 mismatched types")
            found = re.findall(r"^gen\.rs:(\d+):\d+: error(?:\[(E\d+)\])?: (.*)$", r.stderr, re.M)
            errors = [(int(n), (code + " " + m.strip()).strip()) for n, code, m in found]
            if not errors and r.returncode != 0:
                errors = [(0, "compiler failed: " + (r.stderr + r.stdout).strip()[:300])]
            return errors

        return self.each(one, names)

    @staticmethod
    def parse(r, pattern):
        errors = [(int(n), m.strip()) for n, m in re.findall(pattern, r.stderr + "\n" + r.stdout, re.M)]
        if not errors and r.returncode != 0:
            errors = [(0, "compiler failed: " + (r.stderr + r.stdout).strip()[:300])]
        return errors

    def survey(self, langs, minimal):
        path = os.path.join(self.dir, "result.json")
        found = sources(minimal)
        refused = self.convert(found)
        result = {"ebmgen": {n: {"status": "refused", "errors": [[0, refused[n], ""]]} for n in refused}}
        names = [n for n in found if n not in refused]
        result["accepted"] = self.accepted([n for n in MUST_BE_REFUSED if n in names])
        for lang in langs:
            check_disk()
            print("surveying {}...".format(lang), file=sys.stderr, flush=True)
            failed = self.generate(lang, names)
            ok = [n for n in names if failed[n] is None]
            compiled = self.rust_check(lang, ok) if lang in RUST else getattr(self, lang)(ok)
            result[lang] = {}
            for n in names:
                if failed[n] is not None:
                    result[lang][n] = {"status": "generation", "errors": [[0, failed[n], ""]]}
                    continue
                with open(self.generated(lang, n), encoding="utf-8") as f:
                    text = f.read().split("\n")
                errors = [[no, m, text[no - 1].strip()[:300] if 0 < no <= len(text) else ""] for no, m in compiled[n]]
                result[lang][n] = {"status": "compile" if errors else "ok", "errors": errors}
            with open(path, "w", encoding="utf-8") as f:
                json.dump(result, f, indent=1, ensure_ascii=False)
        return result


def load(name):
    path = os.path.join(OUT, name, "result.json")
    if not os.path.exists(path):
        sys.exit("no result: " + path)
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def cause_of(lang, message, code):
    for cause, langs, message_pattern, code_pattern in CAUSES:
        if lang in langs.split() and re.search(message_pattern, message) and re.search(code_pattern, code):
            return cause
    return None


def causes(result):
    """{cause: {lang: {formats}}} and the errors no cause matches, one for each format."""
    table = collections.defaultdict(lambda: collections.defaultdict(set))
    unknown = []
    for lang in LANGS:
        for name, r in result.get(lang, {}).items():
            if r["status"] != "compile":
                continue
            known = {cause_of(lang, m, code) for _, m, code in r["errors"]}
            # one mistake in the syntax makes many errors behind it
            if known == {None} and any(TOP_LEVEL.search(code) for _, _, code in r["errors"]):
                known = {"statement outside of a format"}
            if known == {None}:
                unknown.append((lang, name, *r["errors"][0]))
            for cause in known - {None}:
                table[cause][lang].add(name)
    return table, unknown


def report(result, verbose):
    print("=== generated code that does not compile ===")
    total = len(result["ebmgen"]) + max([len(result[lang]) for lang in LANGS if lang in result] or [0])
    print("{} formats, {} of them refused by ebmgen".format(total, len(result["ebmgen"])))
    width = max(len(lang) for lang in LANGS)
    print("{:{}} {:>10} {:>8} {:>5}".format("", width, "generation", "compile", "ok"))
    for lang in LANGS:
        if lang in result:
            count = collections.Counter(r["status"] for r in result[lang].values())
            print("{:{}} {:>10} {:>8} {:>5}".format(lang, width, count["generation"], count["compile"], count["ok"]))
    for name, generators in result.get("accepted", {}).items():
        print("{} has to be refused: {}".format(name, "NOT by " + " ".join(generators) if generators else "ok"))
    table, unknown = causes(result)
    print("=== causes (formats in each language; a format can have several) ===")
    for cause in sorted(table, key=lambda c: -sum(len(v) for v in table[c].values())):
        by_lang = " ".join("{}={}".format(lang, len(table[cause][lang])) for lang in LANGS if lang in table[cause])
        print("  {:38} {}".format(cause, by_lang))
        if verbose:
            for name in sorted(set().union(*table[cause].values())):
                print("       {}: {}".format(name, " ".join(lang for lang in LANGS if name in table[cause].get(lang, ()))))
    if unknown:
        print("=== cause not known: {} ===".format(len(unknown)))
        for lang, name, no, message, code in unknown:
            print("  {} {}:{}: {} | {}".format(lang, name, no, message[:120], code[:100]))


def compare(before, after):
    """What changed: the status of formats, and the counts of causes."""
    print("=== changes ===")
    for lang in ["ebmgen", *LANGS]:
        if lang not in before or lang not in after:
            continue
        for name in sorted(set(before[lang]) | set(after[lang])):
            a = before[lang].get(name, {"status": "-"})
            b = after[lang].get(name, {"status": "-"})
            if a["status"] != b["status"]:
                why = b["errors"][0][1][:120] if b.get("errors") else ""
                print("  {:8} {}: {} -> {} {}".format(lang, name, a["status"], b["status"], why).rstrip())
    old, new = causes(before)[0], causes(after)[0]
    for cause in sorted(set(old) | set(new)):
        for lang in LANGS:
            if lang not in before or lang not in after:
                continue
            a, b = len(old.get(cause, {}).get(lang, ())), len(new.get(cause, {}).get(lang, ()))
            if a != b:
                print("  {:8} {}: {} -> {}".format(lang, cause, a, b))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lang", action="append", choices=list(LANGS), help="only this language (can be repeated)")
    ap.add_argument("--minimal", action="store_true", help="the formats in test/survey/ instead of the real ones")
    ap.add_argument("--name", default="latest", help="directory of the result in save/_survey_compile/")
    ap.add_argument("--compare", metavar="NAME", help="show what changed since the result NAME")
    ap.add_argument("--report-only", action="store_true", help="report the result --name again, without a new survey")
    ap.add_argument("-v", "--verbose", action="store_true", help="name the formats of each cause")
    ap.add_argument("-j", "--jobs", type=int, default=3, help="compilers to run at a time (default: %(default)s)")
    args = ap.parse_args()
    if args.jobs < 1:
        ap.error("-j must be at least 1")
    # before the survey, which can take minutes
    before = load(args.compare) if args.compare else None
    if args.report_only:
        result = load(args.name)
    else:
        os.makedirs(OUT, exist_ok=True)
        check_disk()
        result = Survey(args.name, args.jobs).survey(args.lang or list(LANGS), args.minimal)
    report(result, args.verbose)
    if before is not None:
        compare(before, result)


if __name__ == "__main__":
    main()
