// Driver of the cross language test for ebm2swift. See ../README.md for the protocol.
// run.py compiles it with the generated file and formats.swift, which it writes from the
// generated file: the table of the formats (Swift cannot find a class by its name) and the
// getters of each class (Mirror does not see a computed property).
import Foundation

// A getter property of a class: the value of a member of a union field, nil when it is not there
protocol CrossGetters {
    func crossGetters() -> [(String, Any?)]
}

struct CrossFormat {
    let decode: ([UInt8]) throws -> (value: AnyObject, next: Int, encode: () throws -> [UInt8])
}

func cross_raw<T: RawRepresentable>(_ x: T) -> Any { x.rawValue }

func cross_json(_ s: String) -> String {
    var r = "\""
    for u in s.unicodeScalars {
        switch u {
        case "\"": r += "\\\""
        case "\\": r += "\\\\"
        default:
            if u.value < 0x20 || u.value >= 0x7f {
                r += String(format: "\\u%04x", u.value & 0xffff)
            }
            else {
                r += String(u)
            }
        }
    }
    return r + "\""
}

func cross_int(_ v: Int64) -> String { v < 0 ? cross_json("i64:\(v)") : "\(v)" }

func cross_float(_ v: Double) -> String {
    if v.isNaN {
        return cross_json("f:nan")
    }
    return cross_json("f:" + String(format: "%016llx", v.bitPattern))
}

// nil for nothing: an optional that holds no value
func cross_unwrap(_ v: Any) -> Any? {
    let m = Mirror(reflecting: v)
    if m.displayStyle == .optional {
        guard let first = m.children.first else {
            return nil
        }
        return cross_unwrap(first.value)
    }
    return v
}

func cross_members(_ v: AnyObject, _ out: inout [(String, String)]) {
    var mirror: Mirror? = Mirror(reflecting: v)
    while let m = mirror {
        for child in m.children {
            guard let name = child.label, let x = cross_unwrap(child.value) else {
                continue
            }
            // the storage of a union belongs to v
            if name.hasPrefix("_"), Mirror(reflecting: x).displayStyle == .class {
                cross_members(x as AnyObject, &out)
            }
            else {
                out.append((name, cross_dump(x)))
            }
        }
        mirror = m.superclassMirror
    }
    if let g = v as? CrossGetters {
        for (name, x) in g.crossGetters() {
            if let x = x.flatMap(cross_unwrap) {
                out.append(("?" + name, cross_dump(x)))
            }
        }
    }
}

// A list is a JSON array; a struct is a JSON object
func cross_dump(_ v: Any) -> String {
    guard let v = cross_unwrap(v) else {
        return "null"
    }
    switch v {
    case let b as Bool: return b ? "1" : "0"
    case let x as Int: return cross_int(Int64(x))
    case let x as Int8: return cross_int(Int64(x))
    case let x as Int16: return cross_int(Int64(x))
    case let x as Int32: return cross_int(Int64(x))
    case let x as Int64: return cross_int(x)
    case let x as UInt8: return "\(x)"
    case let x as UInt16: return "\(x)"
    case let x as UInt32: return "\(x)"
    case let x as UInt64: return "\(x)"
    case let x as Float: return cross_float(Double(x))
    case let x as Double: return cross_float(x)
    case let x as any RawRepresentable: return cross_dump(cross_raw(x))
    default: break
    }
    let m = Mirror(reflecting: v)
    if m.displayStyle == .collection {
        return "[" + m.children.map { cross_dump($0.value) }.joined(separator: ",") + "]"
    }
    if m.displayStyle == .class {
        var out: [(String, String)] = []
        cross_members(v as AnyObject, &out)
        return "{" + out.map { cross_json($0.0) + ":" + $0.1 }.joined(separator: ",") + "}"
    }
    return cross_json("unknown:\(type(of: v))")
}

// A BgnError is a check that the generated code makes (an error report, an assertion, the end of
// the input). A trap (an index out of range, an overflow) ends the process.
func cross_describe(_ e: Error) -> (String, Bool) {
    if let b = e as? BgnError {
        return ("BgnError: \(b.message)", false)
    }
    return ("\(type(of: e)): \(e)", true)
}

func cross_run(_ f: CrossFormat, _ data: [UInt8]) -> [(String, String)] {
    let decoded: (value: AnyObject, next: Int, encode: () throws -> [UInt8])
    do {
        decoded = try f.decode(data)
    }
    catch {
        let (text, crash) = cross_describe(error)
        return [("s", cross_json("decode")), ("e", cross_json(text)), ("c", crash ? "true" : "false")]
    }
    var res: [(String, String)] = [("n", "\(decoded.next)"), ("v", cross_dump(decoded.value))]
    do {
        let encoded = try decoded.encode()
        res += [("s", cross_json("ok")), ("o", cross_json(encoded.map { String(format: "%02x", $0) }.joined()))]
    }
    catch {
        let (text, crash) = cross_describe(error)
        res += [("s", cross_json("encode")), ("e", cross_json(text)), ("c", crash ? "true" : "false")]
    }
    return res
}

func cross_hex(_ s: Substring) -> [UInt8] {
    var out: [UInt8] = []
    var i = s.startIndex
    while i < s.endIndex, let j = s.index(i, offsetBy: 2, limitedBy: s.endIndex) {
        out.append(UInt8(s[i..<j], radix: 16) ?? 0)
        i = j
    }
    return out
}

let cross_args = CommandLine.arguments
let cross_start = Int(cross_args[2]) ?? 0
let cross_text = try! String(contentsOfFile: cross_args[1], encoding: .utf8)
var cross_i = 0
for line in cross_text.split(separator: "\n", omittingEmptySubsequences: false) {
    if cross_i >= cross_start && !line.isEmpty {
        let parts = line.split(separator: "\t", maxSplits: 1, omittingEmptySubsequences: false)
        let name = String(parts[0])
        // a format inside another one is a class of the file as well
        let format = crossFormats[name] ?? crossFormats[String(name.split(separator: ".").last ?? "")]
        var res: [(String, String)]
        if let format = format {
            res = cross_run(format, cross_hex(parts.count > 1 ? parts[1] : ""))
        }
        else {
            res = [("s", cross_json("decode")), ("e", cross_json("no format \(name)")), ("c", "true")]
        }
        res.append(("i", "\(cross_i)"))
        print("{" + res.map { cross_json($0.0) + ":" + $0.1 }.joined(separator: ",") + "}")
        fflush(stdout)
    }
    cross_i += 1
}
