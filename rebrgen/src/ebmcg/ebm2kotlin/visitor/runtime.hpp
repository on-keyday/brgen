/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats (--no-runtime leaves it out, for a second
    // file of the same package). An integer in an expression is a Long: a field, a parameter and an
    // element of an array have the type of their width, and are converted where they are read and
    // written. A u64 is its bits in a Long.
    constexpr std::string_view kotlin_runtime = R"KOTLIN(/** A failure of a decode or an encode. A program tells failures apart by [kind]; the text can change. */
class BgnException internal constructor(kind: Kind, path: String, what: String) : RuntimeException(if (path.isEmpty()) what else path + ": " + what) {
    enum class Kind {
        /** not known */
        UNSPECIFIED,
        /** the input ends too early: with more bytes the decode can succeed */
        SHORT_INPUT,
        /** the input is wrong, or ends too early inside a range of a known length */
        INVALID,
        /** a value cannot be written */
        VALUE,
        /** there is no room to write to (not in Kotlin: the output grows) */
        SHORT_OUTPUT,
        /** the generated code cannot do it */
        UNSUPPORTED
    }

    constructor(message: String) : this(Kind.UNSPECIFIED, "", message)

    var kind: Kind = kind
        private set

    /** The field, as "Message.body", or the format or the function. "" if it is not known. */
    val path: String = path

    /**
     * Of a decode: where the read that failed starts, from the first byte of the input. For a check, where the
     * last read before it starts. -1 if it is not known, and always -1 for an encode. An Int, as an input is an array.
     */
    var offset: Int = -1
        private set

    /** Of a SHORT_INPUT: with fewer bytes more than this the decode cannot get past the field. 0 if it is not known. */
    var needed: Long = 0
        private set

    private var left = -1
    private var placed = false
    private var ofWholeInput = false

    override val message: String
        get() = if (offset < 0) super.message.toString() else super.message + " (at offset " + offset + ")"

    // the input ends: missing more bytes are needed where left bytes are left
    internal fun missing(missing: Long, left: Long): BgnException {
        this.needed = missing
        this.left = left.toInt()
        return this
    }

    // r is the innermost input that the error passes: only it knows the place
    internal fun inInput(r: BgnReader): BgnException {
        if (!placed) {
            placed = true
            offset = r.place(left)
        }
        return this
    }

    // the bytes of a range of a known length are there: an end inside it is wrong data
    internal fun inRange(r: BgnReader): BgnException {
        inInput(r)
        if (kind == Kind.SHORT_INPUT && !ofWholeInput) {
            kind = Kind.INVALID
            needed = 0
        }
        return this
    }

    // a range that is read at an offset of the whole input ends with it, also inside of another range
    internal fun inWholeInput(r: BgnReader): BgnException {
        inInput(r)
        ofWholeInput = true
        return this
    }

    // r has the bytes of a field (`input = data`): they are the whole input of what is read from them
    internal fun inBytes(r: BgnReader, fixed: Boolean): BgnException {
        ofWholeInput = false
        return if (fixed) inRange(r) else inInput(r)
    }

    // an encode has no input that could be wrong or go on
    internal fun inEncode(): BgnException {
        placed = true
        if (kind == Kind.INVALID || kind == Kind.SHORT_INPUT) {
            kind = Kind.VALUE
            needed = 0
        }
        return this
    }
}

// BgnReader, BgnWriter and Bgn are of the generated code: a program passes and gets a ByteArray
internal class BgnReader(val data: ByteArray, var pos: Int = 0) {
    // where data[0] is in the input of the outermost decode, or -1, and where the last read starts in data
    private var base = 0
    private var last = pos

    init {
        if (pos < 0 || pos > data.size) {
            throw BgnException("the offset $pos is not in the data")
        }
    }

    internal constructor(data: ByteArray, pos: Int, base: Int) : this(data, pos) {
        this.base = base
    }

    fun remaining(): Long = (data.size - pos).toLong()

    fun read(n: Long, path: String = ""): ByteArray {
        skip(n, path, "")
        return data.copyOfRange(last, pos)
    }

    private fun take(n: Long, path: String, who: String): ByteArray {
        skip(n, path, who)
        return data.copyOfRange(last, pos)
    }

    // checks that n bytes are there, and goes past them: last is where they start
    private fun skip(n: Long, path: String, who: String) {
        last = pos
        val left = data.size - pos
        if (n < 0) {
            throw BgnException(BgnException.Kind.INVALID, path, "length out of range: " + n.toULong()).inInput(this)
        }
        if (n > left) {
            val bytes = if (n == 1L) "1 byte" else "$n bytes"
            throw BgnException(BgnException.Kind.SHORT_INPUT, path, "input ends: " + (if (who.isEmpty()) "$bytes needed, " else "$who$bytes, ") + left + " left").missing(n - left, left.toLong()).inInput(this)
        }
        pos += n.toInt()
    }

    // where an error is in the input of the outermost decode, or -1; left: the bytes after it, -1 for the last read
    internal fun place(left: Int): Int = if (base < 0) -1 else base + (if (left < 0) last else data.size - left)

    // where the last read starts in the input of the outermost decode, or -1
    internal fun at(): Int = place(-1)

    // the input that is the next n bytes of this one
    internal fun range(n: Long, path: String): BgnReader = BgnReader(take(n, path, "the range needs "), 0, at())

    // the input from here on, for ranges at an offset of it
    internal fun whole(): BgnReader = BgnReader(data, pos, base)

    // the input that is n bytes at the offset start of this one, which is the whole input; null: all from there
    internal fun rangeAt(start: Long, n: Long?, path: String): BgnReader {
        val size = remaining()
        last = pos
        // a u64 above the range of Long is negative here
        if (start >= 0 && start <= size) {
            last = pos + start.toInt()
            val length = n ?: (size - start)
            if (length >= 0 && length <= size - start) {
                return BgnReader(data.copyOfRange(last, last + length.toInt()), 0, at())
            }
        }
        val end = start + (n ?: 0L)
        val what = "subrange out of the input: " + (n?.toULong() ?: "all") + " bytes at offset " + start.toULong() + ", but the input has " + size
        if (start < 0 || (n != null && n < 0) || end < 0) {
            throw BgnException(BgnException.Kind.INVALID, path, what).inInput(this)
        }
        throw BgnException(BgnException.Kind.SHORT_INPUT, path, what).missing(end - size, size - (last - pos)).inWholeInput(this)
    }

    // An unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
    fun uint(n: Int, le: Boolean, path: String = ""): Long {
        skip(n.toLong(), path, "")
        val s = last
        var v = 0L
        for (i in 0 until n) {
            v = (v shl 8) or (data[s + (if (le) n - 1 - i else i)].toLong() and 0xff)
        }
        return v
    }

    fun int(n: Int, le: Boolean, path: String = ""): Long {
        val unused = 64 - n * 8
        return (uint(n, le, path) shl unused) shr unused
    }

    // as a Float: a way through a Double makes a signalling NaN quiet
    fun f32(le: Boolean, path: String): Float = Float.fromBits(uint(4, le, path).toInt())

    fun float(n: Int, le: Boolean, path: String = ""): Double {
        val bits = uint(n, le, path)
        return if (n == 4) Float.fromBits(bits.toInt()).toDouble() else Double.fromBits(bits)
    }
}

internal class BgnWriter {
    private var buf = ByteArray(64)
    private var len = 0

    fun size(): Long = len.toLong()

    fun data(): ByteArray = buf.copyOf(len)

    private fun grow(n: Int) {
        if (len + n > buf.size) {
            buf = buf.copyOf(maxOf(buf.size * 2, len + n))
        }
    }

    fun write(b: ByteArray) {
        grow(b.size)
        b.copyInto(buf, len)
        len += b.size
    }

    // The low n bytes of v: encode has checked that the value of the field fits in them
    fun uint(v: Long, n: Int, le: Boolean) {
        grow(n)
        var x = v
        for (i in 0 until n) {
            buf[len + (if (le) i else n - 1 - i)] = x.toByte()
            x = x ushr 8
        }
        len += n
    }

    fun f32(v: Float, le: Boolean) {
        uint(v.toRawBits().toLong(), 4, le)
    }

    fun float(v: Double, n: Int, le: Boolean) {
        uint(if (n == 4) v.toFloat().toRawBits().toLong() else v.toRawBits(), n, le)
    }
}

internal object Bgn {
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

    fun head(a: ByteArray, n: Long, path: String = ""): ByteArray {
        if (n < 0 || n > a.size) {
            throw BgnException(BgnException.Kind.VALUE, path, "${a.size} elements, but the length is ${n.toULong()}")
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

    // the integer of a float, toward zero
    fun f2i(x: Double): Long {
        if (!(x >= -9.2233720368547758e18 && x < 9.2233720368547758e18)) {
            throw BgnException("$x does not fit in 64 bits")
        }
        return x.toLong()
    }

    fun f2u(x: Double): Long = if (x >= 9.2233720368547758e18) f2i(x - 9.2233720368547758e18) xor Long.MIN_VALUE else f2i(x)

    fun f32(bits: Long): Double = Float.fromBits(bits.toInt()).toDouble()
    fun f64(bits: Long): Double = Double.fromBits(bits)
    fun f32bits(v: Double): Long = v.toFloat().toRawBits().toLong() and 0xffffffffL
    fun f64bits(v: Double): Long = v.toRawBits()

    // the f32 nearest to v
    fun toF32(v: Double): Double = v.toFloat().toDouble()

    fun f16(bits: Long): Double {
        val sign = (bits and 0x8000) shl 48
        val exponent = (bits shr 10) and 0x1f
        val fraction = bits and 0x3ff
        if (exponent == 0L) {
            val value = fraction.toDouble() / 16777216
            return if (sign == 0L) value else -value
        }
        return f64(sign or ((if (exponent == 0x1fL) 0x7ffL else exponent + 1008) shl 52) or (fraction shl 42))
    }

    // rounds to the nearest, and to even in the middle
    fun f16bits(v: Double): Long {
        val bits = f64bits(v)
        val sign = (bits shr 48) and 0x8000
        var rest = bits and Long.MAX_VALUE
        if (rest > 0x7ff0000000000000L) {
            val fraction = (rest shr 42) and 0x3ff
            return sign or 0x7c00 or (if (fraction == 0L) 0x200L else fraction)
        }
        if (rest >= 0x40effe0000000000L) {
            return sign or 0x7c00
        }
        if (rest <= 0x3e60000000000000L) {
            return sign
        }
        var shift = 42
        if (rest >= 0x3f10000000000000L) {
            rest -= 0x3f00000000000000L
        } else {
            shift = 1051 - (rest shr 52).toInt()
            rest = (rest and 0xfffffffffffffL) or 0x10000000000000L
        }
        return sign or ((rest + (1L shl (shift - 1)) - 1 + ((rest shr shift) and 1)) shr shift)
    }

    fun toF16(v: Double): Double = f16(f16bits(v))

    // the f32 nearest to an integer
    fun i2f32(v: Long): Double = v.toFloat().toDouble()
    fun u2f32(v: Long): Double = if (v >= 0) i2f32(v) else i2f32((v ushr 1) or (v and 1)) * 2.0

    // the float of a u64
    fun u2f(v: Long): Double = if (v >= 0) v.toDouble() else (v ushr 1 or (v and 1)).toDouble() * 2.0

    fun le(): Boolean = java.nio.ByteOrder.nativeOrder() == java.nio.ByteOrder.LITTLE_ENDIAN
}
)KOTLIN";

}  // namespace CODEGEN_NAMESPACE
