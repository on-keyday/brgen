/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // The runtime of the generated code: the reader, the writer, the exception and the helpers.
    // All of it is @safe (ADR 0082); it does not rely on an Error of D (a RangeError, a failed
    // assert), which -release and -boundscheck=off remove.
    inline constexpr std::string_view d_runtime = R"D(/// the kinds of a failure
enum BgnErrorKind {
    shortInput, /// the input ends: more of it can help
    invalid, /// the input is wrong
    value, /// a value cannot be encoded
    shortOutput, /// the output has no room
    unsupported, /// the format is not supported
}

/// the failure of decode or encode. msg is the whole text: `<path>: <what>`
class BgnException : Exception {
    BgnErrorKind kind;
    long offset; /// where the input ends or the value is, -1 when not known
    long needed; /// how many bytes more the input needs, 0 when not known
    string path; /// the names in the .bgn of where it failed (`Message.body`), or empty

    this(BgnErrorKind kind, string msg, long offset = -1, long needed = 0, string path = "", string file = __FILE__, size_t line = __LINE__) pure nothrow @safe {
        super(msg, file, line);
        this.kind = kind;
        this.offset = offset;
        this.needed = needed;
        this.path = path;
    }
}

private BgnException bgnFail(BgnErrorKind kind, string path, string what, long offset = -1, long needed = 0) {
    return new BgnException(kind, path.length > 0 ? path ~ ": " ~ what : what, offset, needed, path);
}

string bgnStr(long v) pure nothrow {
    if (v == 0) return "0";
    const neg = v < 0;
    ulong u = neg ? 0 - cast(ulong) v : cast(ulong) v;
    char[20] buf;
    size_t i = buf.length;
    while (u != 0) {
        buf[--i] = cast(char) ('0' + u % 10);
        u /= 10;
    }
    return (neg ? "-" : "") ~ buf[i .. $].idup;
}

private string bgnBytes(long n) pure nothrow { return n == 1 ? "1 byte" : bgnStr(n) ~ " bytes"; }

/// the reader of the input. BgnReader, BgnWriter and the bgn functions are of the generated code
/// (ADR 0079): they are public only for the files that use this runtime (--runtime-module). A
/// program decodes with decode, decodeNext and decodeInto, and encodes with encode and encodeTo
struct BgnReader {
    private const(ubyte)[] data;
    long pos;
    /// the end is the end of a range of a known length: an input that ends in it is wrong
    private bool bounded;
}

BgnReader bgnReader(const(ubyte)[] data, long pos = 0) {
    if (pos < 0 || pos > cast(long) data.length)
        throw new BgnException(BgnErrorKind.invalid, "the offset " ~ bgnStr(pos) ~ " is not in the data");
    BgnReader r;
    r.data = data;
    r.pos = pos;
    return r;
}

BgnReader bgnReader(BgnReader r) { return r; }

/// the reader of bytes that were read (`x :T(input = data)`): bounded when more input cannot
/// change them
BgnReader bgnRangeReader(const(ubyte)[] data, bool bounded) {
    auto r = bgnReader(data);
    r.bounded = bounded;
    return r;
}

long bgnRemaining(ref const BgnReader r) { return cast(long) r.data.length - r.pos; }
bool bgnBounded(ref const BgnReader r) { return r.bounded; }

/// the reader of n bytes from the position
BgnReader bgnSub(ref const BgnReader r, long offset, long n, string path = "", bool bounded = true) {
    const rest = cast(long) r.data.length - r.pos;
    if (offset < 0 || n < 0)
        throw bgnFail(BgnErrorKind.invalid, path, "a length is negative: " ~ bgnStr(n), r.pos);
    if (offset > rest || n > rest - offset) {
        const left = offset > rest ? 0 : rest - offset;
        throw bgnFail(r.bounded ? BgnErrorKind.invalid : BgnErrorKind.shortInput, path, "input ends: the range needs " ~ bgnBytes(n) ~ ", " ~ bgnStr(left) ~ " left", r.pos + offset, r.bounded ? 0 : n - left);
    }
    BgnReader s;
    s.data = r.data[cast(size_t) (r.pos + offset) .. cast(size_t) (r.pos + offset + n)];
    s.bounded = bounded;
    return s;
}

/// the reader of the next n bytes; r goes after them
BgnReader bgnTake(ref BgnReader r, long n, string path = "") {
    auto s = r.bgnSub(0, n, path);
    r.pos += n;
    return s;
}

/// the rest of the input as a reader of its own, which ends where r ends
BgnReader bgnRest(ref const BgnReader r) { return r.bgnSub(0, r.bgnRemaining(), "", r.bounded); }

private void bgnNeed(ref const BgnReader r, long n, string path) {
    if (n < 0)
        throw bgnFail(BgnErrorKind.invalid, path, "a length is negative: " ~ bgnStr(n), r.pos);
    const left = cast(long) r.data.length - r.pos;
    if (n > left) {
        // more input does not help: the range has its length
        if (r.bounded)
            throw bgnFail(BgnErrorKind.invalid, path, "the range ends early: " ~ bgnBytes(n) ~ " needed, " ~ bgnStr(left) ~ " left", r.pos);
        throw bgnFail(BgnErrorKind.shortInput, path, "input ends: " ~ bgnBytes(n) ~ " needed, " ~ bgnStr(left) ~ " left", r.pos, n - left);
    }
}

/// the next n bytes, as a copy (or a slice of the input with --borrow-input)
ubyte[] bgnRead(ref BgnReader r, long n, string path = "") {
    r.bgnNeed(n, path);
    auto b = r.data[cast(size_t) r.pos .. cast(size_t) (r.pos + n)].dup;
    r.pos += n;
    return b;
}

const(ubyte)[] bgnBorrow(ref BgnReader r, long n, string path = "") {
    r.bgnNeed(n, path);
    auto b = r.data[cast(size_t) r.pos .. cast(size_t) (r.pos + n)];
    r.pos += n;
    return b;
}

ubyte[] bgnPeek(ref const BgnReader r, long n, string path = "") {
    r.bgnNeed(n, path);
    return r.data[cast(size_t) r.pos .. cast(size_t) (r.pos + n)].dup;
}

const(ubyte)[] bgnPeekBorrow(ref const BgnReader r, long n, string path = "") {
    r.bgnNeed(n, path);
    return r.data[cast(size_t) r.pos .. cast(size_t) (r.pos + n)];
}

/// an unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
long bgnReadUint(ref BgnReader r, long n, bool le, string path = "") {
    r.bgnNeed(n, path);
    ulong v = 0;
    foreach (i; 0 .. n) {
        v = (v << 8) | r.data[cast(size_t) (r.pos + (le ? n - 1 - i : i))];
    }
    r.pos += n;
    return cast(long) v;
}

long bgnReadInt(ref BgnReader r, long n, bool le, string path = "") {
    const v = r.bgnReadUint(n, le, path);
    const unused = cast(int) (64 - n * 8);
    return unused == 0 ? v : (v << unused) >> unused;
}

/// the writer of the output, which grows
struct BgnWriter {
    ubyte[] data;
}

long bgnSize(ref const BgnWriter w) { return cast(long) w.data.length; }

void bgnWrite(ref BgnWriter w, const(ubyte)[] b) { w.data ~= b; }

/// the low n bytes of v: encode has checked that the value of the field fits in them
void bgnWriteUint(ref BgnWriter w, long v, long n, bool le) {
    ulong x = cast(ulong) v;
    const start = w.data.length;
    w.data.length = start + cast(size_t) n;
    foreach (i; 0 .. cast(size_t) n) {
        w.data[start + (le ? i : cast(size_t) n - 1 - i)] = cast(ubyte) (x & 0xff);
        x >>= 8;
    }
}

bool bgnLe() {
    version (LittleEndian) return true;
    else return false;
}

long bgnLen(A)(auto ref A a) { return cast(long) a.length; }

private void bgnCheckIndex(size_t len, long i) {
    if (i < 0 || i >= cast(long) len)
        throw new BgnException(BgnErrorKind.invalid, "index " ~ bgnStr(i) ~ " is out of range: the length is " ~ bgnStr(cast(long) len));
}

auto bgnAt(A)(auto ref A a, long i) {
    bgnCheckIndex(a.length, i);
    return a[cast(size_t) i];
}

/// the index, to assign to the element
size_t bgnIdx(A)(ref A a, long i) {
    bgnCheckIndex(a.length, i);
    return cast(size_t) i;
}

/// the first n bytes, to write
const(ubyte)[] bgnHead(const(ubyte)[] a, long n) {
    if (n < 0 || n > cast(long) a.length)
        throw new BgnException(BgnErrorKind.value, "need " ~ bgnStr(n) ~ " bytes but the length is " ~ bgnStr(cast(long) a.length));
    return a[0 .. cast(size_t) n];
}

/// a value that may not be there (a getter of a field that the format may not have)
struct BgnOpt(T) {
    T value;
    bool has;
}

BgnOpt!(BgnMut!T) bgnSome(T)(T v) { return BgnOpt!(BgnMut!T)(v, true); }

T bgnGet(T)(BgnOpt!T x) {
    if (!x.has)
        throw new BgnException(BgnErrorKind.invalid, "the value is not set");
    return x.value;
}

auto bgnMap(alias f, T)(BgnOpt!T x) {
    alias U = typeof(f(x.value));
    return x.has ? BgnOpt!U(f(x.value), true) : BgnOpt!U.init;
}

/// a new pointer that holds v
T* bgnNewOf(T)(T v) {
    auto p = new T;
    *p = v;
    return p;
}

/// the value of a pointer that a decode reads into: made when the pointer is null
ref T bgnMade(T)(ref T* p) {
    if (p is null)
        p = new T;
    return *p;
}

/// the value of a pointer, which must be there
ref inout(T) bgnDeref(T)(inout(T)* p) {
    if (p is null)
        throw new BgnException(BgnErrorKind.invalid, "the value is not set");
    return *p;
}

/// the zero of .bgn of a type: D's .init of a float is NaN, and that of an enum its first member
T bgnZero(T)() {
    import std.traits : isFloatingPoint, isStaticArray;
    static if (isStaticArray!T) {
        T a;
        foreach (ref x; a) x = bgnZero!(typeof(a[0]))();
        return a;
    }
    else static if (is(T == enum) || isFloatingPoint!T) return cast(T) 0;
    else return T.init;
}

/// a fixed length array: the elements from a, that has to have N of them
T[N] bgnToArr(size_t N, T, A)(auto ref A a) {
    if (a.length != N)
        throw new BgnException(BgnErrorKind.invalid, "the array does not have " ~ bgnStr(N) ~ " elements");
    T[N] r = bgnZero!(T[N])();
    foreach (i; 0 .. N) r[i] = a[i];
    return r;
}

/// the bytes that are read into a fixed length array: an alignment reads fewer than N of them
/// (the rest are zero), more than N is an error
void bgnSetHead(T, size_t N, A)(ref T[N] a, auto ref A b) {
    if (b.length > N)
        throw new BgnException(BgnErrorKind.invalid, "the array does not have " ~ bgnStr(cast(long) b.length) ~ " elements");
    foreach (i; 0 .. N) a[i] = i < b.length ? b[i] : bgnZero!T();
}

T[N] bgnArrFill(size_t N, T, alias make)() {
    T[N] r;
    foreach (ref x; r) x = make();
    return r;
}

U[] bgnMapSeq(U, A)(auto ref A a) {
    auto r = new U[a.length];
    foreach (i, x; a) r[i] = bgnKeep!U(bgnVal(x));
    return r;
}

/// the type of a copy of a value of T: a const value (of a const method) gives a value that is
/// not const, to its elements and to what it points to
template BgnMut(T) {
    import std.traits : Unqual;
    static if (is(T == U*, U)) alias BgnMut = BgnMut!U*;
    else static if (is(T == U[N], U, size_t N)) alias BgnMut = BgnMut!U[N];
    else static if (is(T == U[], U)) alias BgnMut = BgnMut!U[];
    else alias BgnMut = Unqual!T;
}

/// a copy of v, and of all that it holds: a slice and a pointer are shared by `=` of D
BgnMut!T bgnCopy(T)(auto ref T v) {
    static if (is(T == U*, U)) {
        if (v is null) return null;
        return bgnNewOf(bgnCopy(*v));
    }
    else static if (is(T == U[N], U, size_t N)) {
        BgnMut!T r;
        foreach (i; 0 .. N) r[i] = bgnCopy(v[i]);
        return r;
    }
    else static if (is(T == U[], U)) {
        auto r = new BgnMut!U[v.length];
        foreach (i; 0 .. v.length) r[i] = bgnCopy(v[i]);
        return r;
    }
    else static if (is(T == struct)) {
        BgnMut!T r;
        foreach (i, ref f; r.tupleof) f = bgnCopy(v.tupleof[i]);
        return r;
    }
    else return v;
}

double bgnFmod(double a, double b) { return a % b; }

/// / and % round to zero, as in C. long.min / -1 is long.min
long bgnDiv(long a, long b) {
    if (b == 0) throw new BgnException(BgnErrorKind.invalid, "division by zero");
    if (b == -1) return 0 - a;
    return a / b;
}

long bgnMod(long a, long b) {
    if (b == 0) throw new BgnException(BgnErrorKind.invalid, "division by zero");
    if (b == -1) return 0;
    return a % b;
}

/// the order, the division and >> of two u64
bool bgnUlt(long a, long b) { return cast(ulong) a < cast(ulong) b; }

long bgnUdiv(long a, long b) {
    if (b == 0) throw new BgnException(BgnErrorKind.invalid, "division by zero");
    return cast(long) (cast(ulong) a / cast(ulong) b);
}

long bgnUmod(long a, long b) {
    if (b == 0) throw new BgnException(BgnErrorKind.invalid, "division by zero");
    return cast(long) (cast(ulong) a % cast(ulong) b);
}

/// shifts of 64 or more bits give 0 (or the sign); a negative amount is as a large one. D masks
/// the amount as x86 does
long bgnShl(long a, long n) { return n < 0 || n >= 64 ? 0 : a << n; }
long bgnShr(long a, long n) { return n < 0 || n >= 64 ? 0 : cast(long) (cast(ulong) a >> n); }
long bgnSar(long a, long n) { return n < 0 || n >= 64 ? (a < 0 ? -1 : 0) : a >> n; }

/// the integer of a float, toward zero
long bgnf2i(double x) {
    if (!(x >= -9.2233720368547758e18 && x < 9.2233720368547758e18))
        throw new BgnException(BgnErrorKind.value, "the float does not fit in 64 bits");
    return cast(long) x;
}

long bgnf2u(double x) {
    return x >= 9.2233720368547758e18 ? bgnf2i(x - 9.2233720368547758e18) ^ long.min : bgnf2i(x);
}

/// the float of the bits of an f32 or an f64, and the bits of the float
float bgnF32(long bits) {
    union U { uint i; float f; }
    U u;
    u.i = cast(uint) bits;
    return u.f;
}

double bgnF64(long bits) {
    union U { long i; double f; }
    U u;
    u.i = bits;
    return u.f;
}

long bgnF32bits(float v) {
    union U { uint i; float f; }
    U u;
    u.f = v;
    return u.i;
}

long bgnF64bits(double v) {
    union U { long i; double f; }
    U u;
    u.f = v;
    return u.i;
}

/// the same for an f16
float bgnF16(long bits) {
    const sign = (bits & 0x8000) << 48;
    const exponent = (bits >> 10) & 0x1f;
    const fraction = bits & 0x3ff;
    if (exponent == 0) {
        const value = cast(double) fraction / 16777216.0;
        return cast(float) (sign == 0 ? value : -value);
    }
    return cast(float) bgnF64(sign | ((exponent == 0x1f ? 0x7ffL : exponent + 1008) << 52) | (fraction << 42));
}

/// rounds to the nearest, and to even in the middle
long bgnF16bits(double v) {
    const bits = bgnF64bits(v);
    const sign = (bits >> 48) & 0x8000;
    long rest = bits & long.max;
    if (rest > 0x7ff0000000000000L) {
        const fraction = (rest >> 42) & 0x3ff;
        return sign | 0x7c00 | (fraction == 0 ? 0x200L : fraction);
    }
    if (rest >= 0x40effe0000000000L) return sign | 0x7c00;
    if (rest <= 0x3e60000000000000L) return sign;
    long shift = 42;
    if (rest >= 0x3f10000000000000L) {
        rest -= 0x3f00000000000000L;
    }
    else {
        shift = 1051 - (rest >> 52);
        rest = (rest & 0xfffffffffffffL) | 0x10000000000000L;
    }
    const odd = (rest >> shift) & 1;
    return sign | ((rest + (1L << (shift - 1)) - 1 + odd) >> shift);
}

double bgntoF16(double v) { return bgnF16(bgnF16bits(v)); }

/// the f32 nearest to v, and to an integer
double bgntoF32(double v) { return cast(float) v; }
double bgni2f32(long v) { return cast(float) v; }
double bgnu2f32(long v) { return cast(float) cast(ulong) v; }

/// the float of a u64
double bgnu2f(long v) { return cast(double) cast(ulong) v; }

/// the value of an integer of an expression kept in a field of the type: its low bits. The only
/// place where an integer is cut to a width (the rule may change for all languages)
T bgnKeep(T)(long v) { return cast(T) v; }

/// the integer of an expression of a value kept in a field
long bgnVal(T)(T v) { return cast(long) v; }
)D";

}  // namespace CODEGEN_NAMESPACE
