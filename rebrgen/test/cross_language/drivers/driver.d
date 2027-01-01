// Driver of the cross language test for ebm2d. See ../README.md for the protocol.
// run.py compiles it with the generated module (generated.d) and formats.d, which has the formats.
// The fields and the getters are found when it is compiled: the union structs (`kind` and the members
// m0, m1 ...) give the fields of the member that they hold, as members of the struct that has them.
module driver;

import std.algorithm : startsWith;
import std.array : join;
import std.conv : to;
import std.format : format;
import std.stdio : File, stdout;
import std.string : split;
import std.traits;
import generated;
import formats;

string crossJson(const(char)[] s) {
    string r = "\"";
    foreach (char c; s) {
        if (c == '"' || c == '\\') r ~= "\\" ~ c;
        else if (c < 0x20 || c >= 0x7f) r ~= format("\\u%04x", cast(uint) c);
        else r ~= c;
    }
    return r ~ "\"";
}

enum isOpt(T) = is(T == BgnOpt!U, U);
enum isUnion(T) = is(T == struct) && __traits(hasMember, T, "kind") && __traits(hasMember, T, "arm0") && __traits(hasMember, T, "m0");

// a field without a name in the .bgn: bgnField<id>, as field<id>
string crossName(string name) {
    return name.startsWith("bgnField") ? "field" ~ name["bgnField".length .. $] : name;
}

void crossMembers(T)(ref T v, ref string[] res) {
    static foreach (i; 0 .. T.tupleof.length) {{
        alias F = typeof(T.tupleof[i]);
        enum name = crossName(__traits(identifier, T.tupleof[i]));
        static if (is(F == BgnReader)) {
        }
        else static if (isUnion!F) {
            // the storage of a union belongs to v: the member that it holds
            static foreach (k; 0 .. F.tupleof.length) {
                static if (__traits(identifier, F.tupleof[k]) != "kind") {
                    if (v.tupleof[i].kind == to!int(__traits(identifier, F.tupleof[k])[1 .. $]) + 1) {
                        alias M = typeof(F.tupleof[k]);
                        static if (is(M == struct)) crossMembers(v.tupleof[i].tupleof[k], res);
                        else static if (is(M == S*, S) && is(S == struct)) {
                            if (v.tupleof[i].tupleof[k] !is null) crossMembers(*v.tupleof[i].tupleof[k], res);
                        }
                        else res ~= crossJson(name) ~ ":" ~ crossDump(v.tupleof[i].tupleof[k]);
                    }
                }
            }
        }
        else static if (isPointer!F) {
            if (v.tupleof[i] !is null) res ~= crossJson(name) ~ ":" ~ crossDump(v.tupleof[i]);
        }
        else res ~= crossJson(name) ~ ":" ~ crossDump(v.tupleof[i]);
    }}
    // the getters give BgnOpt!U or U*; a fn of the .bgn gives a value, and may change v
    static foreach (m; __traits(allMembers, T)) {
        static foreach (f; __traits(getOverloads, T, m)) {
            static if (!__traits(isStaticFunction, f) && Parameters!f.length == 0 && (isOpt!(ReturnType!f) || isPointer!(ReturnType!f))) {
                try {
                    auto g = __traits(getMember, v, m)();
                    static if (isOpt!(ReturnType!f)) {
                        if (g.has) res ~= crossJson("?" ~ m) ~ ":" ~ crossDump(g.value);
                    }
                    else if (g !is null) res ~= crossJson("?" ~ m) ~ ":" ~ crossDump(g);
                }
                catch (BgnException e) {
                }
            }
        }
    }
}

string crossDump(T)(ref T v) {
    static if (is(T == enum)) {
        auto x = cast(OriginalType!T) v;
        return crossDump(x);
    }
    else static if (is(immutable T == immutable bool)) return v ? "1" : "0";
    else static if (isIntegral!T) return to!string(v);
    else static if (isFloatingPoint!T) {
        const double x = v;
        return x != x ? `"f:nan"` : format(`"f:%016x"`, *cast(const(ulong)*) &x);
    }
    else static if (isPointer!T) return v is null ? "null" : crossDump(*v);
    else static if (isArray!T) {
        string[] parts;
        foreach (ref x; v) parts ~= crossDump(x);
        return "[" ~ parts.join(",") ~ "]";
    }
    else static if (is(T == struct)) {
        string[] parts;
        crossMembers(v, parts);
        return "{" ~ parts.join(",") ~ "}";
    }
    else return `"unknown"`;
}

string[] crossFailed(string where, Throwable e) {
    // an Error (a range, a division) is a crash: the generated code checks before
    const crash = cast(BgnException) e is null;
    return [`"s":` ~ crossJson(where), `"e":` ~ crossJson(typeid(e).name ~ ": " ~ e.msg), `"c":` ~ (crash ? "true" : "false")];
}

string[] crossRun(T)(const(ubyte)[] data) {
    T v;
    size_t pos = 0;
    try {
        // decode returns a new value, so EBM_CROSS_REUSE has nothing to decode into
        v = T.decodeNext(data, pos);
    }
    catch (Throwable e) return crossFailed("decode", e);
    auto res = [`"n":` ~ to!string(pos), `"v":` ~ crossDump(v)];
    try {
        res ~= `"o":` ~ crossJson(format("%(%02x%)", v.encode()));
        return res ~ `"s":"ok"`;
    }
    catch (Throwable e) return res ~ crossFailed("encode", e);
}

void main(string[] args) {
    const start = to!size_t(args[2]);
    size_t i = 0;
    foreach (line; File(args[1]).byLineCopy) {
        scope (exit) i++;
        if (i < start || line.length == 0) continue;
        const parts = line.split("\t");
        ubyte[] data;
        for (size_t k = 0; k + 1 < parts[1].length; k += 2) data ~= to!ubyte(parts[1][k .. k + 2], 16);
        string[] res = [`"s":"decode"`, `"e":"no such format"`, `"c":true`];
        static foreach (f; crossFormats) {
            if (parts[0] == f[0]) res = crossRun!(__traits(getMember, generated, f[1]))(data);
        }
        stdout.writeln("{", res.join(","), `,"i":`, i, "}");
        stdout.flush();
    }
}
