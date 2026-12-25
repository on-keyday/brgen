/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats (--no-runtime leaves it out, for a second
    // file that imports the first one). An integer is an int of 64 bits: a u64 is its bits (2^63
    // and above are negative). An int of JavaScript (dart2js) is not one of 64 bits: decode and
    // encode throw an UnsupportedError there.
    constexpr std::string_view dart_runtime = R"DART(class BgnException implements Exception {
  final String message;
  BgnException(this.message);
  @override
  String toString() => 'BgnException: $message';
}

class BgnReader {
  final Uint8List data;
  int pos;

  BgnReader(this.data, [this.pos = 0]) {
    if (pos < 0 || pos > data.length) {
      throw BgnException('the offset $pos is not in the data');
    }
  }

  int remaining() => data.length - pos;

  Uint8List read(int n) {
    final rest = data.length - pos;
    if (n < 0 || n > rest) {
      throw BgnException('unexpected EOF: need $n bytes but got $rest');
    }
    final s = Uint8List.sublistView(data, pos, pos + n);
    pos += n;
    return Uint8List.fromList(s);
  }

  // An unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
  int uint(int n, bool le) {
    final rest = data.length - pos;
    if (n > rest) {
      throw BgnException('unexpected EOF: need $n bytes but got $rest');
    }
    var v = 0;
    for (var i = 0; i < n; i++) {
      v = (v << 8) | data[pos + (le ? n - 1 - i : i)];
    }
    pos += n;
    return v;
  }

  int int_(int n, bool le) {
    return uint(n, le).toSigned(n * 8);
  }

  double float(int n, bool le) {
    final bits = uint(n, le);
    return n == 4 ? Bgn.f32(bits) : Bgn.f64(bits);
  }
}

class BgnWriter {
  Uint8List _buf = Uint8List(64);
  int _len = 0;

  int size() => _len;

  Uint8List data() => Uint8List.fromList(Uint8List.sublistView(_buf, 0, _len));

  void _reserve(int n) {
    if (_len + n > _buf.length) {
      final b = Uint8List(_buf.length * 2 > _len + n ? _buf.length * 2 : _len + n);
      b.setRange(0, _len, _buf);
      _buf = b;
    }
  }

  void write(List<int> b) {
    _reserve(b.length);
    _buf.setRange(_len, _len + b.length, b);
    _len += b.length;
  }

  // The low n bytes of v: encode has checked that the value of the field fits in them
  void uint(int v, int n, bool le) {
    _reserve(n);
    for (var i = 0; i < n; i++) {
      _buf[_len + (le ? i : n - 1 - i)] = v & 0xff;
      v >>>= 8;
    }
    _len += n;
  }

  // a value out of the range of an f32 is written as an infinity
  void float(double v, int n, bool le) {
    uint(n == 4 ? Bgn.f32bits(v) : Bgn.f64bits(v), n, le);
  }
}

abstract final class Bgn {
  // An int of 64 bits: not on JavaScript (dart2js), where an int is a double, 1 is 1.0, and the
  // bits above 32 are lost
  static final bool int64 = !identical(1, 1.0);

  static void check() {
    if (!int64) {
      throw UnsupportedError('this code needs an int of 64 bits: run it on the Dart VM, as a native program or as WebAssembly (dart2wasm), not as JavaScript (dart2js)');
    }
  }

  static int index(int size, int i) {
    if (i < 0 || i >= size) {
      throw BgnException('index $i is out of range: the length is $size');
    }
    return i;
  }

  static T at<T>(List<T> a, int i) => a[index(a.length, i)];

  // << and >> of a negative number of bits or of 64 or more
  static int shl(int a, int n) => n < 0 || n >= 64 ? 0 : a << n;
  static int sar(int a, int n) => n < 0 || n >= 64 ? (a < 0 ? -1 : 0) : a >> n;
  static int shr(int a, int n) => n < 0 || n >= 64 ? 0 : a >>> n;

  static Uint8List head(Uint8List a, int n) {
    if (n < 0 || n > a.length) {
      throw BgnException('need $n bytes but the length is ${a.length}');
    }
    return Uint8List.sublistView(a, 0, n);
  }

  static Uint8List append(Uint8List a, int v) {
    final b = Uint8List(a.length + 1);
    b.setRange(0, a.length, a);
    b[a.length] = v;
    return b;
  }

  static bool bytesEqual(Uint8List a, Uint8List b) {
    if (a.length != b.length) {
      return false;
    }
    for (var i = 0; i < a.length; i++) {
      if (a[i] != b[i]) {
        return false;
      }
    }
    return true;
  }

  static T unwrap<T>(T? x) => x ?? (throw BgnException('the value is not set'));

  static T cast<T>(Object? x) => x is T ? x : throw BgnException('the union field does not hold $T');

  // / and % round to zero, as in C
  static int div(int a, int b) => b == 0 ? throw BgnException('division by zero') : a ~/ b;
  static int mod(int a, int b) => b == 0 ? throw BgnException('division by zero') : a.remainder(b);

  // the order, the division and % of two u64
  static bool ult(int a, int b) => (a ^ 0x8000000000000000) < (b ^ 0x8000000000000000);
  static int udiv(int a, int b) {
    if (b == 0) {
      throw BgnException('division by zero');
    }
    if (b < 0) {
      return ult(a, b) ? 0 : 1;
    }
    if (a >= 0) {
      return a ~/ b;
    }
    final q = ((a >>> 1) ~/ b) << 1;
    final r = a - q * b;
    return ult(r, b) ? q : q + 1;
  }

  static int umod(int a, int b) => a - udiv(a, b) * b;

  // an integer of a float that has no fraction
  static int int_(double x) {
    if (!(x >= -9.2233720368547758e18 && x < 9.2233720368547758e18) || x.truncateToDouble() != x) {
      throw BgnException('not an integer: $x');
    }
    return x.toInt();
  }

  static final ByteData _bits = ByteData(8);

  static double f32(int bits) {
    _bits.setUint32(0, bits & 0xffffffff);
    return _bits.getFloat32(0);
  }

  static double f64(int bits) {
    _bits.setInt64(0, bits);
    return _bits.getFloat64(0);
  }

  static int f32bits(double v) {
    _bits.setFloat32(0, v);
    return _bits.getUint32(0);
  }

  static int f64bits(double v) {
    _bits.setFloat64(0, v);
    return _bits.getInt64(0);
  }

  // the f32 nearest to v
  static double toF32(double v) => f32(f32bits(v));

  // the float of a u64
  static double u2f(int v) => v >= 0 ? v.toDouble() : ((v >>> 1) | (v & 1)).toDouble() * 2.0;

  static bool le() => Endian.host == Endian.little;
}
)DART";

}  // namespace CODEGEN_NAMESPACE
