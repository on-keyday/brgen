/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats (--no-runtime leaves it out). An integer in
    // an expression is an int64: a field, a parameter and an element of an array have the type of
    // their width, and are converted where they are read and written (bgnTo*). A u64 is its bits
    // in an int64. Nothing here depends on a Defect: each check raises a BgnError first, so the
    // code does the same with -d:danger.
    constexpr std::string_view nim_runtime = R"NIM(type
  BgnErrorKind* = enum
    bekShortInput, bekInvalid, bekValue, bekShortOutput, bekUnsupported
  BgnError* = object of CatchableError
    kind*: BgnErrorKind
    offset*: int64 ## where the input ends or the value is, -1 when not known
    needed*: int64 ## how many bytes more the input needs, 0 when not known
    path*: string ## the names in the .bgn of where it failed (`Message.body`), or empty

  ## BgnReader, BgnWriter and the bgn procs are of the generated code (ADR 0079): they are
  ## exported only for the files that use this runtime (--runtime-module). A program decodes
  ## with decode(T, data, pos) and decodeInto(self, data, pos), and encodes with encode and encodeTo
  BgnReader* = object
    data: ptr UncheckedArray[byte]
    len: int64
    pos*: int64
    bounded: bool ## the end is the end of a range of a known length: an input that ends in it is wrong

  BgnWriter* = object
    data*: seq[byte]

## msg is the whole text: `<path>: <what>` (ADR 0074)
proc newBgnError*(kind: BgnErrorKind, msg: string, offset: int64 = -1, needed: int64 = 0, path: string = ""): ref BgnError =
  result = newException(BgnError, msg)
  result.kind = kind
  result.offset = offset
  result.needed = needed
  result.path = path

proc bgnFail(kind: BgnErrorKind, path, what: string, offset: int64 = -1, needed: int64 = 0): ref BgnError =
  newBgnError(kind, (if path.len > 0: path & ": " & what else: what), offset, needed, path)

proc bgnBytes(n: int64): string = (if n == 1: "1 byte" else: $n & " bytes")

proc bgnReader*(data: openArray[byte], pos: int64 = 0): BgnReader =
  if pos < 0 or pos > int64(data.len):
    raise newBgnError(bekInvalid, "the offset " & $pos & " is not in the data")
  if data.len > 0:
    result.data = cast[ptr UncheckedArray[byte]](unsafeAddr data[0])
  result.len = int64(data.len)
  result.pos = pos

## the reader of bytes that were read (`x :T(input = data)`): bounded when more input cannot
## change them (ADR 0074)
proc bgnRangeReader*(data: openArray[byte], bounded: bool): BgnReader =
  result = bgnReader(data)
  result.bounded = bounded

proc bgnRemaining*(r: BgnReader): int64 = r.len - r.pos

proc bgnReader*(r: BgnReader): BgnReader = r

## a new ref that holds v
proc bgnNewOf*[T](v: T): ref T =
  result = new(T)
  result[] = v

## the object of a ref that a decode reads into: made when the ref is nil
proc bgnMade*[T](x: var (ref T)): var T =
  if x == nil:
    x = new(T)
  x[]

## the object of a ref, which must be there
proc bgnDeref*[T](x: ref T): var T =
  if x == nil:
    raise newBgnError(bekInvalid, "the value is not set")
  x[]

## the reader of n bytes from the position, which the reader r keeps alive
proc bgnSub*(r: BgnReader, offset, n: int64, path: string = "", bounded: bool = true): BgnReader =
  if offset < 0 or n < 0:
    raise bgnFail(bekInvalid, path, "a length is negative: " & $n, r.pos)
  if offset > r.len - r.pos or n > r.len - r.pos - offset:
    let left = max(0'i64, r.len - r.pos - offset)
    raise bgnFail((if r.bounded: bekInvalid else: bekShortInput), path, "input ends: the range needs " & bgnBytes(n) & ", " & $left & " left", r.pos + offset, (if r.bounded: 0'i64 else: n - left))
  if n > 0:
    result.data = cast[ptr UncheckedArray[byte]](addr r.data[r.pos + offset])
  result.len = n
  result.bounded = bounded

## the reader of the next n bytes; r goes after them
proc bgnTake*(r: var BgnReader, n: int64, path: string = ""): BgnReader =
  result = r.bgnSub(0, n, path)
  r.pos += n

proc bgnNeed(r: BgnReader, n: int64, path: string) =
  if n < 0:
    raise bgnFail(bekInvalid, path, "a length is negative: " & $n, r.pos)
  if n > r.len - r.pos:
    let left = r.len - r.pos
    if r.bounded:
      # more input does not help: the range has its length
      raise bgnFail(bekInvalid, path, "the range ends early: " & bgnBytes(n) & " needed, " & $left & " left", r.pos)
    raise bgnFail(bekShortInput, path, "input ends: " & bgnBytes(n) & " needed, " & $left & " left", r.pos, n - left)

## the rest of the input as a reader of its own (ADR 0061), which ends where r ends
proc bgnRest*(r: BgnReader): BgnReader = r.bgnSub(0, r.bgnRemaining(), "", r.bounded)
proc bgnBounded*(r: BgnReader): bool = r.bounded

proc bgnRead*(r: var BgnReader, n: int64, path: string = ""): seq[byte] =
  r.bgnNeed(n, path)
  result = newSeq[byte](int(n))
  for i in 0 ..< int(n):
    result[i] = r.data[r.pos + int64(i)]
  r.pos += n

proc bgnPeek*(r: BgnReader, n: int64, path: string = ""): seq[byte] =
  r.bgnNeed(n, path)
  result = newSeq[byte](int(n))
  for i in 0 ..< int(n):
    result[i] = r.data[r.pos + int64(i)]

## an unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
proc bgnReadUint*(r: var BgnReader, n: int64, le: bool, path: string = ""): int64 =
  r.bgnNeed(n, path)
  var v: uint64 = 0
  for i in 0 ..< n:
    v = (v shl 8) or uint64(r.data[r.pos + (if le: n - 1 - i else: i)])
  r.pos += n
  cast[int64](v)

proc bgnReadInt*(r: var BgnReader, n: int64, le: bool, path: string = ""): int64 =
  let v = r.bgnReadUint(n, le, path)
  let unused = 64 - n * 8
  ashr(v shl unused, unused)

proc bgnToBits(v: int64, n: int64, le: bool, data: var seq[byte]) =
  var x = cast[uint64](v)
  let start = data.len
  data.setLen(start + int(n))
  for i in 0 ..< int(n):
    data[start + (if le: i else: int(n) - 1 - i)] = uint8(x and 0xff)
    x = x shr 8

proc bgnSize*(w: BgnWriter): int64 = int64(w.data.len)

proc bgnWrite*(w: var BgnWriter, b: openArray[byte]) = w.data.add(b)

## the low n bytes of v: encode has checked that the value of the field fits in them
proc bgnWriteUint*(w: var BgnWriter, v: int64, n: int64, le: bool) = bgnToBits(v, n, le, w.data)

proc bgnLe*(): bool = cpuEndian == littleEndian

proc bgnLen*[T](a: openArray[T]): int64 = int64(a.len)

proc bgnCheckIndex[T](a: openArray[T], i: int64) =
  if i < 0 or i >= int64(a.len):
    raise newBgnError(bekInvalid, "index " & $i & " is out of range: the length is " & $a.len)

proc bgnAt*[T](a: openArray[T], i: int64): T =
  bgnCheckIndex(a, i)
  a[int(i)]

## the index, to assign to the element
proc bgnIdx*[T](a: openArray[T], i: int64): int =
  bgnCheckIndex(a, i)
  int(i)

## the first n bytes, to write
proc bgnHead*(a: openArray[byte], n: int64): seq[byte] =
  if n < 0 or n > int64(a.len):
    raise newBgnError(bekValue, "need " & $n & " bytes but the length is " & $a.len)
  @(a.toOpenArray(0, int(n) - 1))

proc bgnGet*[T](x: Option[T]): T =
  if x.isNone:
    raise newBgnError(bekInvalid, "the value is not set")
  x.unsafeGet

proc bgnMap*[T, U](x: Option[T], f: proc (x: T): U {.nimcall.}): Option[U] =
  if x.isSome: some(f(x.unsafeGet)) else: none(U)

proc bgnFill*[T](n: int, make: proc (): T): seq[T] =
  result = newSeq[T](n)
  for i in 0 ..< n:
    result[i] = make()

## a fixed length array: the elements from a, that has to have N of them
proc bgnToArr*[N: static int, T](a: openArray[T]): array[N, T] =
  if a.len != N: raise newBgnError(bekInvalid, "the array does not have " & $N & " elements")
  for i in 0 ..< N:
    result[i] = a[i]

## the bytes that are read into a fixed length array: an alignment reads fewer than N of them
## (the rest are zero), more than N is an error
proc bgnSetHead*[N: static int, T](a: var array[N, T], b: openArray[T]) =
  if b.len > N: raise newBgnError(bekInvalid, "the array does not have " & $b.len & " elements")
  for i in 0 ..< N:
    a[i] = (if i < b.len: b[i] else: default(T))

proc bgnArrFill*[N: static int, T](make: proc (): T {.nimcall.}): array[N, T] =
  for x in result.mitems: x = make()

proc bgnMapSeq*[T, U](a: openArray[T], f: proc (x: T): U {.nimcall.}): seq[U] =
  result = newSeq[U](a.len)
  for i in 0 ..< a.len:
    result[i] = f(a[i])

## a copy of v, and of all that it holds: an object that holds itself is a ref
proc bgnCopy*[T](v: T): T =
  when T is ref:
    if v == nil: return nil
    result = new(typeof(v[]))
    result[] = bgnCopy(v[])
  elif T is array:
    for i in 0 ..< v.len:
      result[i] = bgnCopy(v[i])
  elif T is seq:
    result = newSeq[typeof(v[0])](v.len)
    for i in 0 ..< v.len:
      result[i] = bgnCopy(v[i])
  elif T is object:
    result = v
    for a, b in fields(result, v):
      a = bgnCopy(b)
  else:
    v

proc bgnFmod*(a, b: float64): float64 = a mod b

## / and % round to zero, as in C. low(int64) / -1 is low(int64)
proc bgnDiv*(a, b: int64): int64 =
  if b == 0:
    raise newBgnError(bekInvalid, "division by zero")
  if b == -1: return 0'i64 -% a
  a div b

proc bgnMod*(a, b: int64): int64 =
  if b == 0:
    raise newBgnError(bekInvalid, "division by zero")
  if b == -1: return 0
  a mod b

## the order, the division and >> of two u64
proc bgnUlt*(a, b: int64): bool = cast[uint64](a) < cast[uint64](b)

proc bgnUdiv*(a, b: int64): int64 =
  if b == 0:
    raise newBgnError(bekInvalid, "division by zero")
  cast[int64](cast[uint64](a) div cast[uint64](b))

proc bgnUmod*(a, b: int64): int64 =
  if b == 0:
    raise newBgnError(bekInvalid, "division by zero")
  cast[int64](cast[uint64](a) mod cast[uint64](b))

## shifts of 64 or more bits give 0 (or the sign); a negative amount is as a large one
proc bgnShl*(a, n: int64): int64 =
  if n < 0 or n >= 64: 0'i64 else: a shl n

proc bgnShr*(a, n: int64): int64 =
  if n < 0 or n >= 64: 0'i64 else: cast[int64](cast[uint64](a) shr n)

proc bgnSar*(a, n: int64): int64 =
  if n < 0 or n >= 64: (if a < 0: -1'i64 else: 0'i64) else: ashr(a, n)

## the integer of a float, toward zero
proc bgnF2i*(x: float64): int64 =
  if not (x >= -9.2233720368547758e18 and x < 9.2233720368547758e18):
    raise newBgnError(bekValue, $x & " does not fit in 64 bits")
  int64(x)

proc bgnF2u*(x: float64): int64 =
  if x >= 9.2233720368547758e18: bgnF2i(x - 9.2233720368547758e18) xor low(int64) else: bgnF2i(x)

## the float of the bits of an f32 or an f64, and the bits of the float
proc bgnF32*(bits: int64): float32 = cast[float32](uint32(bits and 0xffffffff))
proc bgnF64*(bits: int64): float64 = cast[float64](bits)
proc bgnF32bits*(v: float32): int64 = int64(cast[uint32](v))
proc bgnF64bits*(v: float64): int64 = cast[int64](v)

## the same for an f16
proc bgnF16*(bits: int64): float32 =
  let sign = (bits and 0x8000) shl 48
  let exponent = (bits shr 10) and 0x1f
  let fraction = bits and 0x3ff
  if exponent == 0:
    let value = float64(fraction) / 16777216.0
    return float32(if sign == 0: value else: -value)
  float32(bgnF64(sign or ((if exponent == 0x1f: 0x7ff'i64 else: exponent + 1008) shl 52) or (fraction shl 42)))

## rounds to the nearest, and to even in the middle
proc bgnF16bits*(v: float64): int64 =
  let bits = bgnF64bits(v)
  let sign = (bits shr 48) and 0x8000
  var rest = bits and high(int64)
  if rest > 0x7ff0000000000000'i64:
    let fraction = (rest shr 42) and 0x3ff
    return sign or 0x7c00 or (if fraction == 0: 0x200'i64 else: fraction)
  if rest >= 0x40effe0000000000'i64:
    return sign or 0x7c00
  if rest <= 0x3e60000000000000'i64:
    return sign
  var shift = 42'i64
  if rest >= 0x3f10000000000000'i64:
    rest -= 0x3f00000000000000'i64
  else:
    shift = 1051 - (rest shr 52)
    rest = (rest and 0xfffffffffffff'i64) or 0x10000000000000'i64
  let odd = (rest shr shift) and 1
  sign or ((rest + (1'i64 shl (shift - 1)) - 1 + odd) shr shift)

proc bgnToF16*(v: float64): float64 = float64(bgnF16(bgnF16bits(v)))

## the f32 nearest to v, and to an integer
proc bgnToF32*(v: float64): float64 = float64(float32(v))
proc bgnI2f32*(v: int64): float64 = float64(float32(v))
proc bgnU2f32*(v: int64): float64 = float64(float32(cast[uint64](v)))

## the float of a u64
proc bgnU2f*(v: int64): float64 = float64(cast[uint64](v))

## the value of an integer of an expression kept in a field of the type: its low bits. The only
## place where an integer is cut to a width (the rule may change for all languages)
template bgnKeep*(T: typedesc, v: int64): untyped =
  when T is uint64: cast[uint64](v)
  elif T is int64: v
  elif T is uint8 or T is uint16 or T is uint32: T(v and int64(high(T)))
  elif T is int8: cast[int8](uint8(v and 0xff))
  elif T is int16: cast[int16](uint16(v and 0xffff))
  elif T is int32: cast[int32](uint32(v and 0xffffffff))
  else: {.error: "bgnKeep of an unknown type".}

## the integer of an expression of a value kept in a field
template bgnVal*(v: untyped): int64 =
  when typeof(v) is uint64: cast[int64](v)
  else: int64(v)
)NIM";

}  // namespace CODEGEN_NAMESPACE
