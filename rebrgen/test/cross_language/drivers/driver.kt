// Driver of the cross language test for ebm2kotlin. See ../README.md for the protocol.
// run.py compiles it with the generated file and formats.kt, which it writes from the generated
// file: the table of the formats, and the fields and the getter properties of each class and the
// enums (the JVM keeps a UByte as a byte: the type of a field is known only from the source).
// formats.kt defines crossFormats, crossMembers(v) and crossEnum(v).
import java.io.File
import kotlin.system.exitProcess

class CrossDecoded(val value: Any, val next: Int, val encode: () -> ByteArray)

// a getter that throws has no value
fun <T> crossTry(f: () -> T): Any? = try {
    f()
}
catch (e: Exception) {
    null
}

fun cross_json(s: String): String {
    val r = StringBuilder("\"")
    for (c in s) {
        when {
            c == '"' -> r.append("\\\"")
            c == '\\' -> r.append("\\\\")
            c.code < 0x20 || c.code >= 0x7f -> r.append(String.format("\\u%04x", c.code))
            else -> r.append(c)
        }
    }
    return r.append("\"").toString()
}

fun cross_int(v: Long): String = if (v < 0) cross_json("i64:$v") else "$v"

fun cross_float(v: Double): String {
    if (v.isNaN()) {
        return cross_json("f:nan")
    }
    return cross_json("f:" + String.format("%016x", v.toRawBits()))
}

fun cross_members(v: Any, members: List<Pair<String, Any?>>, out: MutableList<Pair<String, String>>) {
    for ((name, x) in members) {
        if (x == null) {
            continue
        }
        // the storage of a union belongs to v
        val inner = if (name.startsWith("_")) crossMembers(x) else null
        if (inner != null) {
            cross_members(x, inner, out)
        }
        else {
            out.add(Pair(name, cross_dump(x)))
        }
    }
}

// A list is a JSON array; a class is a JSON object
fun cross_dump(v: Any?): String {
    when (v) {
        null -> return "null"
        is Boolean -> return if (v) "1" else "0"
        is Byte -> return cross_int(v.toLong())
        is Short -> return cross_int(v.toLong())
        is Int -> return cross_int(v.toLong())
        is Long -> return cross_int(v)
        is UByte -> return v.toString()
        is UShort -> return v.toString()
        is UInt -> return v.toString()
        is ULong -> return v.toString()
        is Float -> return cross_float(v.toDouble())
        is Double -> return cross_float(v)
        is ByteArray -> return v.joinToString(",", "[", "]") { (it.toInt() and 0xff).toString() }
        is List<*> -> return v.joinToString(",", "[", "]") { cross_dump(it) }
    }
    val raw = crossEnum(v!!)
    if (raw != null) {
        return cross_dump(raw)
    }
    val members = crossMembers(v) ?: return cross_json("unknown:${v::class.java.name}")
    val out = mutableListOf<Pair<String, String>>()
    cross_members(v, members, out)
    return out.joinToString(",", "{", "}") { cross_json(it.first) + ":" + it.second }
}

// A BgnException is a check that the generated code makes (an error report, an assertion, the
// end of the input). The others (an index out of range, a stack overflow) are crashes.
fun cross_describe(e: Throwable): Pair<String, Boolean> {
    if (e is BgnException) {
        return Pair("BgnException: ${e.message}", false)
    }
    return Pair("${e::class.java.name}: ${e.message}", true)
}

fun cross_run(f: (ByteArray) -> CrossDecoded, data: ByteArray): MutableList<Pair<String, String>> {
    val decoded = try {
        f(data)
    }
    catch (e: Throwable) {
        val (text, crash) = cross_describe(e)
        return mutableListOf(Pair("s", cross_json("decode")), Pair("e", cross_json(text)), Pair("c", if (crash) "true" else "false"))
    }
    val res = mutableListOf(Pair("n", "${decoded.next}"), Pair("v", cross_dump(decoded.value)))
    try {
        val encoded = decoded.encode()
        res.add(Pair("s", cross_json("ok")))
        res.add(Pair("o", cross_json(encoded.joinToString("") { String.format("%02x", it.toInt() and 0xff) })))
    }
    catch (e: Throwable) {
        val (text, crash) = cross_describe(e)
        res.add(Pair("s", cross_json("encode")))
        res.add(Pair("e", cross_json(text)))
        res.add(Pair("c", if (crash) "true" else "false"))
    }
    return res
}

fun cross_hex(s: String): ByteArray = ByteArray(s.length / 2) { s.substring(it * 2, it * 2 + 2).toInt(16).toByte() }

fun main(args: Array<String>) {
    val start = args[1].toInt()
    val out = System.out.bufferedWriter()
    for ((i, line) in File(args[0]).readText().split("\n").withIndex()) {
        if (i < start || line.isEmpty()) {
            continue
        }
        val parts = line.split("\t", limit = 2)
        val name = parts[0]
        // a format inside another one is a class of the file as well
        val format = crossFormats[name] ?: crossFormats[name.split(".").last()]
        val res = if (format != null) {
            cross_run(format, cross_hex(if (parts.size > 1) parts[1] else ""))
        }
        else {
            mutableListOf(Pair("s", cross_json("decode")), Pair("e", cross_json("no format $name")), Pair("c", "true"))
        }
        res.add(Pair("i", "$i"))
        out.write(res.joinToString(",", "{", "}") { cross_json(it.first) + ":" + it.second })
        out.write("\n")
        out.flush()
    }
    exitProcess(0)
}
