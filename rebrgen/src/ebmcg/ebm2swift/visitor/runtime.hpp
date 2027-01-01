/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats (--no-runtime leaves it out, for a second
    // file of the same module). An integer in an expression is an Int (64 bits): a field, a
    // parameter and an element of an array have the type of their width, and are converted where
    // they are read and written. A u64 is its bits in an Int.
    constexpr std::string_view swift_runtime = R"SWIFT(/// A failure of a decode or an encode (ADR 0074). A program tells failures apart by `kind`; the text can change.
public struct BgnError: Error, CustomStringConvertible {
    public enum Kind: Sendable {
        /// not known
        case unspecified
        /// the input ends too early: with more bytes the decode can succeed
        case shortInput
        /// the input is wrong, or ends too early inside a range of a known length
        case invalid
        /// a value cannot be written
        case value
        /// there is no room to write to (not in Swift: the output grows)
        case shortOutput
        /// the generated code cannot do it
        case unsupported
    }
    public internal(set) var kind: Kind
    /// The field, as "Message.body", or the format or the function. "" if it is not known.
    public let path: String
    /// Of a decode: where the read that failed starts, from the first byte of the input (also with `at:`).
    /// For a check, where the last read before it starts. -1 if it is not known, and always -1 for an encode.
    public internal(set) var offset: Int = -1
    /// Of a shortInput: with fewer bytes more than this the decode cannot get past the field. 0 if it is not known.
    public internal(set) var needed: Int = 0
    let what: String
    var left: Int = -1
    var placed = false
    var ofWholeInput = false

    // out of line: an error made in a small function (Bgn.at) keeps it small enough to be inlined
    @inline(never)
    public init(_ message: String) { self.init(.unspecified, "", message) }
    @inline(never)
    init(_ kind: Kind, _ path: String, _ what: String) {
        self.kind = kind
        self.path = path
        self.what = what
    }
    /// "<path>: <what> (at offset N)"
    public var message: String {
        let text = path.isEmpty ? what : path + ": " + what
        return offset < 0 ? text : text + " (at offset \(offset))"
    }
    public var description: String { message }

    // the input ends: missing more bytes are needed where left bytes are left
    func missing(_ missing: Int, _ left: Int) -> BgnError {
        var e = self
        e.needed = missing
        e.left = left
        return e
    }
    // r is the innermost reader that the error passes: only it knows the place
    func placed(in r: BgnReader) -> BgnError {
        if placed { return self }
        var e = self
        e.placed = true
        if r.base >= 0 { e.offset = r.base + (left < 0 ? r.last : r.data.count - left) }
        return e
    }
    // the bytes of a range of a known length are there: an end inside it is wrong data
    func inRange(_ r: BgnReader) -> BgnError {
        var e = placed(in: r)
        if e.kind == .shortInput && !e.ofWholeInput {
            e.kind = .invalid
            e.needed = 0
        }
        return e
    }
    // a range that is read at an offset of the whole input ends with it, also inside of another range
    func inWholeInput(_ r: BgnReader) -> BgnError {
        var e = placed(in: r)
        e.ofWholeInput = true
        return e
    }
    // an encode has no input that could be wrong or go on
    func inEncode() -> BgnError {
        var e = self
        e.placed = true
        if e.kind == .invalid || e.kind == .shortInput {
            e.kind = .value
            e.needed = 0
        }
        return e
    }
}

public final class BgnReader {
    public let data: [UInt8]
    public var pos: Int
    // where data[0] is in the input of the outermost decode, or -1, and where the last read starts in data
    let base: Int
    var last = 0

    public init(_ data: [UInt8], _ pos: Int = 0) throws {
        if pos < 0 || pos > data.count {
            throw BgnError("the offset \(pos) is not in the data")
        }
        self.data = data
        self.pos = pos
        self.base = 0
        self.last = pos
    }

    init(_ data: [UInt8], base: Int) {
        self.data = data
        self.pos = 0
        self.base = base
    }

    public func remaining() -> Int { data.count - pos }

    public func read(_ n: Int) throws -> [UInt8] { try take(n, "", "") }

    func read(_ n: Int, _ path: StaticString) throws -> [UInt8] { try take(n, path, "") }

    // the path is a StaticString: no String is made until there is an error
    private func take(_ n: Int, _ path: StaticString, _ who: StaticString) throws -> [UInt8] {
        last = pos
        let left = data.count - pos
        if n < 0 || n > left {
            throw failedTake(n, left, path, who)
        }
        let s = Array(data[pos..<(pos + n)])
        pos += n
        return s
    }

    // out of the way of the reads that do not fail, which stay small enough to be inlined
    @inline(never)
    private func failedTake(_ n: Int, _ left: Int, _ path: StaticString, _ who: StaticString) -> BgnError {
        if n < 0 {
            return BgnError(.invalid, "\(path)", "length out of range: \(n)").placed(in: self)
        }
        let bytes = "\(n) " + (n == 1 ? "byte" : "bytes")
        let before = "\(who)"
        return BgnError(.shortInput, "\(path)", "input ends: " + (before.isEmpty ? bytes + " needed, " : before + bytes + ", ") + "\(left) left").missing(n - left, left).placed(in: self)
    }

    // the reader that is the next n bytes of this one
    func range(_ n: Int, _ path: StaticString) throws -> BgnReader {
        BgnReader(try take(n, path, "the range needs "), base: at())
    }

    // where the last read starts in the input of the outermost decode, or -1
    func at() -> Int { base < 0 ? -1 : base + last }

    // the input from here on, for the ranges at an offset of it
    func whole() -> BgnReader {
        let r = BgnReader(data, base: base)
        r.pos = pos
        r.last = pos
        return r
    }

    // the reader that is n bytes at the offset start of this one, which is the whole input; n nil: all from there
    func rangeAt(_ start: Int, _ n: Int?, _ path: String) throws -> BgnReader {
        let size = remaining()
        if start >= 0 && start <= size {
            last = pos + start
            let len = n ?? (size - start)
            if len >= 0 && len <= size - start {
                return BgnReader(Array(data[last..<(last + len)]), base: at())
            }
        } else {
            last = pos
        }
        let what = "subrange out of the input: " + (n.map { "\($0)" } ?? "all") + " bytes at offset \(start), but the input has \(size)"
        if start < 0 || (n ?? 0) < 0 || start &+ (n ?? 0) < 0 {
            throw BgnError(.invalid, path, what).placed(in: self)
        }
        throw BgnError(.shortInput, path, what).missing(start + (n ?? 0) - size, size - (last - pos)).inWholeInput(self)
    }

    // An unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
    public func uint(_ n: Int, _ le: Bool) throws -> Int { try uint(n, le, "") }

    func uint(_ n: Int, _ le: Bool, _ path: StaticString) throws -> Int {
        let s = try take(n, path, "")
        var v: UInt64 = 0
        for i in 0..<n {
            v = (v << 8) | UInt64(s[le ? n - 1 - i : i])
        }
        return Int(truncatingIfNeeded: v)
    }

    public func int(_ n: Int, _ le: Bool) throws -> Int { try int(n, le, "") }

    func int(_ n: Int, _ le: Bool, _ path: StaticString) throws -> Int {
        let v = try uint(n, le, path)
        let unused = 64 - n * 8
        return (v << unused) >> unused
    }

    public func float(_ n: Int, _ le: Bool) throws -> Double { try float(n, le, "") }

    func float(_ n: Int, _ le: Bool, _ path: StaticString) throws -> Double {
        let bits = try uint(n, le, path)
        return n == 4 ? Double(Float(bitPattern: UInt32(truncatingIfNeeded: bits))) : Double(bitPattern: UInt64(truncatingIfNeeded: bits))
    }
}

public final class BgnWriter {
    public var data: [UInt8] = []

    public init() {}

    public func size() -> Int { data.count }

    public func write(_ b: [UInt8]) { data.append(contentsOf: b) }

    // The low n bytes of v: encode has checked that the value of the field fits in them
    public func uint(_ v: Int, _ n: Int, _ le: Bool) {
        var s = [UInt8](repeating: 0, count: n)
        var x = UInt64(truncatingIfNeeded: v)
        for i in 0..<n {
            s[le ? i : n - 1 - i] = UInt8(truncatingIfNeeded: x)
            x >>= 8
        }
        data.append(contentsOf: s)
    }

    public func float(_ v: Double, _ n: Int, _ le: Bool) {
        uint(n == 4 ? Int(Float(v).bitPattern) : Int(truncatingIfNeeded: v.bitPattern), n, le)
    }
}

public enum Bgn {
    public static func at<T>(_ a: [T], _ i: Int) throws -> T {
        if i < 0 || i >= a.count {
            throw BgnError("index \(i) is out of range: the length is \(a.count)")
        }
        return a[i]
    }

    // The index, to assign to the element
    public static func idx<T>(_ a: [T], _ i: Int) throws -> Int {
        if i < 0 || i >= a.count {
            throw BgnError("index \(i) is out of range: the length is \(a.count)")
        }
        return i
    }

    // the first n bytes, to write
    public static func head(_ a: [UInt8], _ n: Int) throws -> [UInt8] {
        if n < 0 || n > a.count {
            throw BgnError("need \(n) bytes but the length is \(a.count)")
        }
        return Array(a[0..<n])
    }

    public static func fill<T>(_ n: Int, _ make: () throws -> T) rethrows -> [T] {
        var a: [T] = []
        for _ in 0..<n {
            a.append(try make())
        }
        return a
    }

    public static func unwrap<T>(_ x: T?) throws -> T {
        guard let v = x else {
            throw BgnError("the value is not set")
        }
        return v
    }

    public static func cast<T>(_ x: Any?, _ t: T.Type) throws -> T {
        guard let v = x as? T else {
            throw BgnError("the union field does not hold \(T.self)")
        }
        return v
    }

    // / and % round to zero, as in C
    public static func div(_ a: Int, _ b: Int) throws -> Int {
        if b == 0 {
            throw BgnError("division by zero")
        }
        return a.dividedReportingOverflow(by: b).partialValue
    }

    public static func mod(_ a: Int, _ b: Int) throws -> Int {
        if b == 0 {
            throw BgnError("division by zero")
        }
        return a.remainderReportingOverflow(dividingBy: b).partialValue
    }

    // the order, the division and >> of two u64
    public static func ult(_ a: Int, _ b: Int) -> Bool {
        UInt64(truncatingIfNeeded: a) < UInt64(truncatingIfNeeded: b)
    }

    public static func udiv(_ a: Int, _ b: Int) throws -> Int {
        if b == 0 {
            throw BgnError("division by zero")
        }
        return Int(truncatingIfNeeded: UInt64(truncatingIfNeeded: a) / UInt64(truncatingIfNeeded: b))
    }

    public static func umod(_ a: Int, _ b: Int) throws -> Int {
        if b == 0 {
            throw BgnError("division by zero")
        }
        return Int(truncatingIfNeeded: UInt64(truncatingIfNeeded: a) % UInt64(truncatingIfNeeded: b))
    }

    public static func shr(_ a: Int, _ n: Int) -> Int {
        Int(truncatingIfNeeded: UInt64(truncatingIfNeeded: a) >> UInt64(truncatingIfNeeded: n))
    }

    // the integer of a float, toward zero
    public static func f2i(_ x: Double) throws -> Int {
        guard x >= -9.2233720368547758e18 && x < 9.2233720368547758e18 else {
            throw BgnError("\(x) does not fit in 64 bits")
        }
        return Int(x)
    }

    public static func f2u(_ x: Double) throws -> Int {
        x >= 9.2233720368547758e18 ? try f2i(x - 9.2233720368547758e18) ^ Int.min : try f2i(x)
    }

    // the float of the bits of an f32 or an f64, and the bits of the float
    public static func f32(_ bits: Int) -> Double { Double(Float(bitPattern: UInt32(truncatingIfNeeded: bits))) }
    public static func f64(_ bits: Int) -> Double { Double(bitPattern: UInt64(truncatingIfNeeded: bits)) }
    public static func f32bits(_ v: Double) -> Int { Int(Float(v).bitPattern) }
    public static func f64bits(_ v: Double) -> Int { Int(truncatingIfNeeded: v.bitPattern) }

    // the same for an f16. Float16 is not on every platform
    public static func f16(_ bits: Int) -> Double {
        let sign = (bits & 0x8000) << 48
        let exponent = (bits >> 10) & 0x1f
        let fraction = bits & 0x3ff
        if exponent == 0 {
            let value = Double(fraction) / 16777216
            return sign == 0 ? value : -value
        }
        return f64(sign | ((exponent == 0x1f ? 0x7ff : exponent + 1008) << 52) | (fraction << 42))
    }

    // rounds to the nearest, and to even in the middle
    public static func f16bits(_ v: Double) -> Int {
        let bits = f64bits(v)
        let sign = (bits >> 48) & 0x8000
        var rest = bits & Int.max
        if rest > 0x7ff0000000000000 {
            let fraction = (rest >> 42) & 0x3ff
            return sign | 0x7c00 | (fraction == 0 ? 0x200 : fraction)
        }
        if rest >= 0x40effe0000000000 {
            return sign | 0x7c00
        }
        if rest <= 0x3e60000000000000 {
            return sign
        }
        var shift = 42
        if rest >= 0x3f10000000000000 {
            rest -= 0x3f00000000000000
        } else {
            shift = 1051 - (rest >> 52)
            rest = (rest & 0xfffffffffffff) | 0x10000000000000
        }
        let odd = (rest >> shift) & 1
        return sign | ((rest + (1 << (shift - 1)) - 1 + odd) >> shift)
    }

    // the f32 and the f16 nearest to v
    public static func toF32(_ v: Double) -> Double { Double(Float(v)) }
    public static func toF16(_ v: Double) -> Double { f16(f16bits(v)) }

    // the f32 nearest to an integer
    public static func i2f32(_ v: Int) -> Double { Double(Float(v)) }
    public static func u2f32(_ v: Int) -> Double { Double(Float(UInt64(truncatingIfNeeded: v))) }

    // the float of a u64
    public static func u2f(_ v: Int) -> Double { Double(UInt64(truncatingIfNeeded: v)) }

    public static func le() -> Bool { 1.littleEndian == 1 }
}
)SWIFT";

}  // namespace CODEGEN_NAMESPACE
