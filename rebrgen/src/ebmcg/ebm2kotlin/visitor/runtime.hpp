/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats (--no-runtime leaves it out, for a second
    // file of the same package). An integer in an expression is a Long: a field, a parameter and an
    // element of an array have the type of their width, and are converted where they are read and
    // written. A u64 is its bits in a Long.
    constexpr std::string_view kotlin_runtime = R"KOTLIN(class BgnException(message: String) : RuntimeException(message)

class BgnReader(val data: ByteArray, var pos: Int = 0) {
    init {
        if (pos < 0 || pos > data.size) {
            throw BgnException("the offset $pos is not in the data")
        }
    }

    fun remaining(): Long = (data.size - pos).toLong()

    fun read(n: Long): ByteArray {
        val rest = data.size - pos
        if (n < 0 || n > rest) {
            throw BgnException("unexpected EOF: need $n bytes but got $rest")
        }
        val s = data.copyOfRange(pos, pos + n.toInt())
        pos += n.toInt()
        return s
    }

    // An unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
    fun uint(n: Int, le: Boolean): Long {
        val s = read(n.toLong())
        var v = 0L
        for (i in 0 until n) {
            v = (v shl 8) or (s[if (le) n - 1 - i else i].toLong() and 0xff)
        }
        return v
    }

    fun int(n: Int, le: Boolean): Long {
        val unused = 64 - n * 8
        return (uint(n, le) shl unused) shr unused
    }

    fun float(n: Int, le: Boolean): Double {
        val bits = uint(n, le)
        return if (n == 4) Float.fromBits(bits.toInt()).toDouble() else Double.fromBits(bits)
    }
}

class BgnWriter {
    private var buf = ByteArray(64)
    private var len = 0

    fun size(): Long = len.toLong()

    fun data(): ByteArray = buf.copyOf(len)

    fun write(b: ByteArray) {
        if (len + b.size > buf.size) {
            buf = buf.copyOf(maxOf(buf.size * 2, len + b.size))
        }
        b.copyInto(buf, len)
        len += b.size
    }

    // The low n bytes of v: encode has checked that the value of the field fits in them
    fun uint(v: Long, n: Int, le: Boolean) {
        val s = ByteArray(n)
        var x = v
        for (i in 0 until n) {
            s[if (le) i else n - 1 - i] = x.toByte()
            x = x ushr 8
        }
        write(s)
    }

    fun float(v: Double, n: Int, le: Boolean) {
        uint(if (n == 4) v.toFloat().toRawBits().toLong() else v.toRawBits(), n, le)
    }
}

object Bgn {
    fun index(size: Int, i: Long): Int {
        if (i < 0 || i >= size) {
            throw BgnException("index $i is out of range: the length is $size")
        }
        return i.toInt()
    }

    fun <T> at(a: List<T>, i: Long): T = a[index(a.size, i)]
    fun at(a: ByteArray, i: Long): Byte = a[index(a.size, i)]

    // << and >> of 64 or more bits
    fun shl(a: Long, n: Long): Long = if (n < 0 || n >= 64) 0L else a shl n.toInt()
    fun sar(a: Long, n: Long): Long = if (n < 0 || n >= 64) (if (a < 0) -1L else 0L) else a shr n.toInt()
    fun shr(a: Long, n: Long): Long = if (n < 0 || n >= 64) 0L else a ushr n.toInt()

    fun head(a: ByteArray, n: Long): ByteArray {
        if (n < 0 || n > a.size) {
            throw BgnException("need $n bytes but the length is ${a.size}")
        }
        return a.copyOf(n.toInt())
    }

    fun <T> unwrap(x: T?): T = x ?: throw BgnException("the value is not set")

    inline fun <reified T> cast(x: Any?): T = x as? T ?: throw BgnException("the union field does not hold ${T::class.simpleName}")

    // / and % round to zero, as in C
    fun div(a: Long, b: Long): Long = if (b == 0L) throw BgnException("division by zero") else if (b == -1L) -a else a / b
    fun mod(a: Long, b: Long): Long = if (b == 0L) throw BgnException("division by zero") else if (b == -1L) 0L else a % b

    // the order, the division and >> of two u64
    fun ult(a: Long, b: Long): Boolean = java.lang.Long.compareUnsigned(a, b) < 0
    fun udiv(a: Long, b: Long): Long = if (b == 0L) throw BgnException("division by zero") else java.lang.Long.divideUnsigned(a, b)
    fun umod(a: Long, b: Long): Long = if (b == 0L) throw BgnException("division by zero") else java.lang.Long.remainderUnsigned(a, b)

    // an integer of a float that has no fraction
    fun int(x: Double): Long {
        if (!(x >= -9.2233720368547758e18 && x < 9.2233720368547758e18) || x.toLong().toDouble() != x) {
            throw BgnException("not an integer: $x")
        }
        return x.toLong()
    }

    fun f32(bits: Long): Double = Float.fromBits(bits.toInt()).toDouble()
    fun f64(bits: Long): Double = Double.fromBits(bits)
    fun f32bits(v: Double): Long = v.toFloat().toRawBits().toLong() and 0xffffffffL
    fun f64bits(v: Double): Long = v.toRawBits()

    // the float of a u64
    fun u2f(v: Long): Double = if (v >= 0) v.toDouble() else (v ushr 1 or (v and 1)).toDouble() * 2.0

    fun le(): Boolean = java.nio.ByteOrder.nativeOrder() == java.nio.ByteOrder.LITTLE_ENDIAN
}
)KOTLIN";

}  // namespace CODEGEN_NAMESPACE
