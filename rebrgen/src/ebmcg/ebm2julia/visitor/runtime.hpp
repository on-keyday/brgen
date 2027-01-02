/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // The runtime of the generated code: a module of its own in the module of the file, so that
    // the names of the .bgn (a fn `length`) do not change the functions of Base that it calls.
    // The generated code has its exported names by `using .BgnRuntime`. It does not rely on an
    // exception of Julia (a BoundsError, which --check-bounds=no removes, a DivideError, an
    // InexactError): it checks first and throws a BgnError (ADR 0085).
    inline constexpr std::string_view jl_runtime = R"JL(module BgnRuntime

# BgnReader, BgnWriter and the bgn functions are of the generated code (ADR 0079): they are exported
# for the module of the formats and for the files that use this runtime (--runtime-module). A program
# decodes with decode(T, data, pos) and decode!(self, data, pos), and encodes with encode and encode!;
# the methods of decode and encode that take a BgnReader or a BgnWriter are of the generated code too

export BgnErrorKind, BgnError, BgnReader, BgnWriter, bgncopy
export bgnreader, bgnrangereader, bgnremaining, bgnbounded, bgnsub, bgntake, bgnrest
export bgnread, bgnpeek, bgnreaduint, bgnreadint, bgnsize, bgnwrite, bgnwriteuint, bgnle
export bgnlen, bgnat, bgnidx, bgnhead, bgnget, bgnmap, bgnfail, bgnthrow
export bgnfill, bgntoarr, bgnsethead, bgnmapseq, bgnpush
export bgnfmod, bgndiv, bgnmod, bgnult, bgnudiv, bgnumod, bgnshl, bgnshr, bgnsar
export bgnf2i, bgnf2u, bgnf32, bgnf64, bgnf32bits, bgnf64bits, bgnf16, bgnf16bits
export bgntoF16, bgntoF32, bgni2f32, bgnu2f32, bgnu2f, bgnkeep, bgnval

"the kinds of a failure: `BgnErrorKind.shortInput` and the others"
module BgnErrorKind
@enum T shortInput invalid value shortOutput unsupported
end

"""
The failure of decode or encode.

- `kind`: a `BgnErrorKind.T`
- `msg`: the whole text, `<path>: <what>`
- `path`: the names in the .bgn of where it failed (`Message.body`), or empty
- `offset`: where the input ends or the wrong value is, in bytes from the start of the input
  (the byte is `data[offset + 1]`), or -1 when not known
- `needed`: how many bytes more the input needs, or 0 when not known
"""
struct BgnError <: Exception
    kind::BgnErrorKind.T
    msg::String
    path::String
    offset::Int64
    needed::Int64
end

Base.showerror(io::IO, e::BgnError) = print(io, "BgnError(", e.kind, "): ", e.msg)

bgnfail(kind::BgnErrorKind.T, path::String, what::String, offset::Int64 = -1, needed::Int64 = 0) =
    BgnError(kind, isempty(path) ? what : string(path, ": ", what), path, offset, needed)

@noinline bgnthrow(kind::BgnErrorKind.T, msg::String, path::String = "") = throw(BgnError(kind, msg, path, -1, 0))

bgnbytes(n::Integer) = n == 1 ? "1 byte" : string(n, " bytes")

"the reader of the input: pos counts the bytes from the start of data"
mutable struct BgnReader{A<:AbstractVector{UInt8}}
    data::A
    pos::Int64
    # the end is the end of a range of a known length: an input that ends in it is wrong
    bounded::Bool
    # where data starts in the input (for the offset of an error)
    base::Int64
end

function bgnreader(data::AbstractVector{UInt8}, pos::Int64 = 0)
    if pos < 0 || pos > length(data)
        bgnthrow(BgnErrorKind.invalid, string("the position ", pos + 1, " is not in the data"))
    end
    v = view(data, firstindex(data):lastindex(data))
    BgnReader(v, pos, false, 0)
end

bgnreader(r::BgnReader) = r

"the reader of bytes that were read (`x :T(input = data)`): bounded when more input cannot change them"
function bgnrangereader(data::AbstractVector{UInt8}, bounded::Bool)
    r = bgnreader(data)
    r.bounded = bounded
    r
end

bgnremaining(r::BgnReader) = Int64(length(r.data)) - r.pos
bgnbounded(r::BgnReader) = r.bounded

"the reader of n bytes from the position"
function bgnsub(r::BgnReader, offset::Int64, n::Int64, path::String = "", bounded::Bool = true)
    rest = bgnremaining(r)
    if offset < 0 || n < 0
        throw(bgnfail(BgnErrorKind.invalid, path, string("a length is negative: ", n), r.base + r.pos))
    end
    if offset > rest || n > rest - offset
        left = offset > rest ? 0 : rest - offset
        throw(bgnfail(r.bounded ? BgnErrorKind.invalid : BgnErrorKind.shortInput, path,
            string("input ends: the range needs ", bgnbytes(n), ", ", left, " left"), r.base + r.pos + offset, r.bounded ? 0 : n - left))
    end
    start = firstindex(r.data) + r.pos + offset
    BgnReader(view(r.data, start:start+n-1), Int64(0), bounded, r.base + r.pos + offset)
end

"the reader of the next n bytes; r goes after them"
function bgntake(r::BgnReader, n::Int64, path::String = "")
    s = bgnsub(r, Int64(0), n, path)
    r.pos += n
    s
end

"the rest of the input as a reader of its own, which ends where r ends"
bgnrest(r::BgnReader) = bgnsub(r, Int64(0), bgnremaining(r), "", r.bounded)

function bgnneed(r::BgnReader, n::Int64, path::String)
    if n < 0
        throw(bgnfail(BgnErrorKind.invalid, path, string("a length is negative: ", n), r.base + r.pos))
    end
    left = bgnremaining(r)
    if n > left
        # more input does not help: the range has its length
        if r.bounded
            throw(bgnfail(BgnErrorKind.invalid, path, string("the range ends early: ", bgnbytes(n), " needed, ", left, " left"), r.base + r.pos))
        end
        throw(bgnfail(BgnErrorKind.shortInput, path, string("input ends: ", bgnbytes(n), " needed, ", left, " left"), r.base + r.pos, n - left))
    end
    nothing
end

"the next n bytes, as a copy"
function bgnread(r::BgnReader, n::Int64, path::String = "")::Vector{UInt8}
    bgnneed(r, n, path)
    start = firstindex(r.data) + r.pos
    b = Vector{UInt8}(view(r.data, start:start+n-1))
    r.pos += n
    b
end

function bgnpeek(r::BgnReader, n::Int64, path::String = "")::Vector{UInt8}
    bgnneed(r, n, path)
    start = firstindex(r.data) + r.pos
    Vector{UInt8}(view(r.data, start:start+n-1))
end

"an unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits"
function bgnreaduint(r::BgnReader, n::Int64, le::Bool, path::String = "")::Int64
    bgnneed(r, n, path)
    v = UInt64(0)
    start = firstindex(r.data) + r.pos
    for i in 0:n-1
        v = (v << 8) | UInt64(r.data[start + (le ? n - 1 - i : i)])
    end
    r.pos += n
    reinterpret(Int64, v)
end

function bgnreadint(r::BgnReader, n::Int64, le::Bool, path::String = "")::Int64
    v = bgnreaduint(r, n, le, path)
    unused = 64 - n * 8
    unused == 0 ? v : (v << unused) >> unused
end

"the writer of the output, which grows"
mutable struct BgnWriter
    data::Vector{UInt8}
end

bgnsize(w::BgnWriter) = Int64(length(w.data))

bgnwrite(w::BgnWriter, b::AbstractVector{UInt8}) = (append!(w.data, b); nothing)

"the low n bytes of v: encode has checked that the value of the field fits in them"
function bgnwriteuint(w::BgnWriter, v::Int64, n::Int64, le::Bool)
    x = reinterpret(UInt64, v)
    start = length(w.data)
    resize!(w.data, start + n)
    for i in 0:n-1
        w.data[start + 1 + (le ? i : n - 1 - i)] = (x & 0xff) % UInt8
        x >>= 8
    end
    nothing
end

bgnle() = ENDIAN_BOM == 0x04030201

bgnlen(a) = Int64(length(a))

function bgncheckindex(len::Integer, i::Int64)
    if i < 0 || i >= len
        bgnthrow(BgnErrorKind.invalid, string("index ", i, " is out of range: the length is ", len))
    end
    nothing
end

"the element i (from 0)"
function bgnat(a::AbstractVector, i::Int64)
    bgncheckindex(length(a), i)
    @inbounds a[firstindex(a) + i]
end

"the index of the element i (from 0), to assign to it"
function bgnidx(a::AbstractVector, i::Int64)
    bgncheckindex(length(a), i)
    firstindex(a) + i
end

"the first n bytes, to write"
function bgnhead(a::AbstractVector{UInt8}, n::Int64)
    if n < 0 || n > length(a)
        bgnthrow(BgnErrorKind.value, string("need ", n, " bytes but the length is ", length(a)))
    end
    view(a, firstindex(a):firstindex(a)+n-1)
end

"the value, which must be there"
function bgnget(x)
    if x === nothing
        bgnthrow(BgnErrorKind.invalid, "the value is not set")
    end
    x
end

bgnmap(f, x) = x === nothing ? nothing : f(x)

"a fixed length array of n values that make gives"
bgnfill(make, ::Type{T}, n::Integer) where {T} = T[make() for _ in 1:n]

"a fixed length array: the elements from a, that has to have n of them"
function bgntoarr(::Type{T}, n::Integer, a::AbstractVector) where {T}
    if length(a) != n
        bgnthrow(BgnErrorKind.invalid, string("the array does not have ", n, " elements"))
    end
    T[x for x in a]
end

"the bytes that are read into a fixed length array: an alignment reads fewer than its length (the rest are zero), more is an error"
function bgnsethead(a::Vector{T}, b::AbstractVector) where {T}
    if length(b) > length(a)
        bgnthrow(BgnErrorKind.invalid, string("the array does not have ", length(b), " elements"))
    end
    for i in 1:length(a)
        a[i] = i <= length(b) ? b[firstindex(b)+i-1] : zero(T)
    end
    nothing
end

bgnmapseq(::Type{U}, a::AbstractVector) where {U} = U[bgnkeep(U, bgnval(x)) for x in a]

bgnpush(a::Vector, x) = (push!(a, x); nothing)

"""
A copy of v, and of all that it holds: `=` of Julia shares a mutable struct and a vector.
"""
bgncopy(v::Union{Number,Bool,Nothing}) = v
bgncopy(v::Vector{T}) where {T} = isbitstype(T) ? copy(v) : T[bgncopy(x) for x in v]
bgncopy(v::T) where {T} = isbitstype(T) ? v : deepcopy(v)

bgnfmod(a::Float64, b::Float64) = rem(a, b)

"/ and % round to zero, as in C. typemin(Int64) / -1 is typemin(Int64)"
function bgndiv(a::Int64, b::Int64)
    b == 0 && bgnthrow(BgnErrorKind.invalid, "division by zero")
    b == -1 ? 0 - a : div(a, b)
end

function bgnmod(a::Int64, b::Int64)
    b == 0 && bgnthrow(BgnErrorKind.invalid, "division by zero")
    b == -1 ? Int64(0) : rem(a, b)
end

"the order, the division and >> of two u64"
bgnult(a::Int64, b::Int64) = reinterpret(UInt64, a) < reinterpret(UInt64, b)

function bgnudiv(a::Int64, b::Int64)
    b == 0 && bgnthrow(BgnErrorKind.invalid, "division by zero")
    reinterpret(Int64, div(reinterpret(UInt64, a), reinterpret(UInt64, b)))
end

function bgnumod(a::Int64, b::Int64)
    b == 0 && bgnthrow(BgnErrorKind.invalid, "division by zero")
    reinterpret(Int64, rem(reinterpret(UInt64, a), reinterpret(UInt64, b)))
end

"shifts of 64 or more bits give 0 (or the sign); a negative amount is as a large one (Julia shifts the other way)"
bgnshl(a::Int64, n::Int64) = n < 0 || n >= 64 ? Int64(0) : a << n
bgnshr(a::Int64, n::Int64) = n < 0 || n >= 64 ? Int64(0) : a >>> n
bgnsar(a::Int64, n::Int64) = n < 0 || n >= 64 ? (a < 0 ? Int64(-1) : Int64(0)) : a >> n

"the integer of a float, toward zero"
function bgnf2i(x::Float64)::Int64
    if !(x >= -9.2233720368547758e18 && x < 9.2233720368547758e18)
        bgnthrow(BgnErrorKind.value, "the float does not fit in 64 bits")
    end
    unsafe_trunc(Int64, x)
end

bgnf2u(x::Float64)::Int64 = x >= 9.2233720368547758e18 ? xor(bgnf2i(x - 9.2233720368547758e18), typemin(Int64)) : bgnf2i(x)

"the float of the bits of an f16, an f32 or an f64, and the bits of the float"
bgnf16(bits::Int64) = Float64(reinterpret(Float16, bits % UInt16))
bgnf32(bits::Int64) = Float64(reinterpret(Float32, bits % UInt32))
bgnf64(bits::Int64) = reinterpret(Float64, bits)
bgnf16bits(v::Real) = Int64(reinterpret(UInt16, Float16(v)))
bgnf32bits(v::Real) = Int64(reinterpret(UInt32, Float32(v)))
bgnf64bits(v::Real) = reinterpret(Int64, Float64(v))

"the f16 or f32 nearest to v"
bgntoF16(v::Float64) = Float64(Float16(v))
bgntoF32(v::Float64) = Float64(Float32(v))
bgni2f32(v::Int64) = Float64(Float32(v))
bgnu2f32(v::Int64) = Float64(Float32(reinterpret(UInt64, v)))

"the float of a u64"
bgnu2f(v::Int64) = Float64(reinterpret(UInt64, v))

"""
The value of an integer of an expression kept in a field of the type: its low bits. The only
place where an integer is cut to a width (the rule may change for all languages).
"""
bgnkeep(::Type{T}, v::Int64) where {T<:Integer} = v % T
bgnkeep(::Type{Bool}, v::Int64) = v != 0

"the integer of an expression of a value kept in a field"
bgnval(x::UInt64) = reinterpret(Int64, x)
bgnval(x::Integer) = Int64(x)

end
using .BgnRuntime
)JL";

}  // namespace CODEGEN_NAMESPACE
