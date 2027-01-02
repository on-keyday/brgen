/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // The error of every generated file (--no-runtime and --runtime-import leave it out)
    constexpr std::string_view dart_error = R"DART(/// What went wrong in a decode or an encode. A program tells failures apart by [BgnException.kind].
enum BgnErrorKind {
  /// not known
  unspecified,
  /// the input ends too early: with more bytes the decode can succeed
  shortInput,
  /// the input is wrong, or ends too early inside a range of a known length
  invalid,
  /// a value cannot be written
  value,
  /// there is no room to write to (not in Dart: the output grows)
  shortOutput,
  /// the generated code cannot do it
  unsupported,
}

/// A failure of a decode or an encode. The text can change; [kind] does not.
class BgnException implements Exception {
  final BgnErrorKind kind;

  /// The field, as "Message.body", or the format or the function. '' if it is not known.
  final String path;

  /// Of a decode: where the read that failed starts, from the first byte of the input (also with an offset to
  /// decode). For a check, where the last read before it starts. -1 if it is not known, and always -1 for an encode.
  final int offset;

  /// Of a shortInput: with fewer bytes more than this the decode cannot get past the field. 0 if it is not known.
  final int needed;
  final String _what;

  BgnException(String message, {this.kind = BgnErrorKind.unspecified, this.path = '', this.offset = -1, this.needed = 0}) : _what = message;

  /// "<path>: <what> (at offset N)"
  String get message {
    final text = path.isEmpty ? _what : '$path: $_what';
    return offset < 0 ? text : '$text (at offset $offset)';
  }

  @override
  String toString() => 'BgnException: $message';
}
)DART";

    // What every generated file has for itself: a name with _ is seen in its library only. An integer is an
    // int of 64 bits: a u64 is its bits (2^63 and above are negative). An int of JavaScript (dart2js) is not
    // one of 64 bits: decode and encode throw an UnsupportedError there.
    constexpr std::string_view dart_runtime = R"DART(// The error that the code of this file throws: it learns its place on its way out of a decode. Each of the
// methods below changes it and returns it, and it is thrown again with rethrow.
class _BgnFailure extends BgnException {
  BgnErrorKind _kind;
  int _offset = -1;
  int _needed = 0;
  int _left = -1;
  bool _placed = false;
  bool _ofWholeInput = false;

  _BgnFailure(this._kind, String path, String what) : super(what, path: path);

  // of a helper, which does not know the field
  _BgnFailure.of(String what) : this(BgnErrorKind.unspecified, '', what);

  @override
  BgnErrorKind get kind => _kind;
  @override
  int get offset => _offset;
  @override
  int get needed => _needed;

  // the input ends: missing more bytes are needed where left bytes are left
  _BgnFailure missing(int missing, int left) {
    _needed = missing;
    _left = left;
    return this;
  }

  // r is the innermost reader that the error passes: only it knows the place
  _BgnFailure placedIn(_BgnReader r) {
    if (_placed) {
      return this;
    }
    _placed = true;
    if (r.base >= 0) {
      _offset = r.base + (_left < 0 ? r.last : r.data.length - _left);
    }
    return this;
  }

  // the bytes of a range of a known length are there: an end inside it is wrong data
  _BgnFailure inRange(_BgnReader r) {
    placedIn(r);
    if (_kind == BgnErrorKind.shortInput && !_ofWholeInput) {
      _kind = BgnErrorKind.invalid;
      _needed = 0;
    }
    return this;
  }

  // a range that is read at an offset of the whole input ends with it, also inside of another range
  _BgnFailure inWholeInput(_BgnReader r) {
    placedIn(r);
    _ofWholeInput = true;
    return this;
  }

  // r has the bytes of a field (`input = data`): they are the whole input of what is read from them
  _BgnFailure inBytes(_BgnReader r, bool fixed) {
    _ofWholeInput = false;
    return fixed ? inRange(r) : placedIn(r);
  }

  // an encode has no input that could be wrong or go on
  _BgnFailure inEncode() {
    _placed = true;
    if (_kind == BgnErrorKind.invalid || _kind == BgnErrorKind.shortInput) {
      _kind = BgnErrorKind.value;
      _needed = 0;
    }
    return this;
  }
}

class _BgnReader {
  final Uint8List data;
  int pos;
  // where data[0] is in the input of the outermost decode, or -1
  final int base;
  // where the last read starts in data
  int last;

  _BgnReader(this.data, [this.pos = 0])
      : base = 0,
        last = pos {
    if (pos < 0 || pos > data.length) {
      throw _BgnFailure.of('the offset $pos is not in the data');
    }
  }

  // bytes that are at base in the input of the outermost decode (-1: not known)
  _BgnReader.sub(this.data, this.base)
      : pos = 0,
        last = 0;

  int remaining() => data.length - pos;

  Uint8List read(int n, [String path = '']) {
    last = pos;
    final rest = data.length - pos;
    if (n < 0 || n > rest) {
      throw _failedRead(n, rest, path, '');
    }
    final s = Uint8List.sublistView(data, pos, pos + n);
    pos += n;
    return Uint8List.fromList(s);
  }

  _BgnFailure _failedRead(int n, int rest, String path, String who) {
    if (n < 0) {
      return _BgnFailure(BgnErrorKind.invalid, path, 'length out of range: $n').placedIn(this);
    }
    final bytes = '$n ${n == 1 ? 'byte' : 'bytes'}';
    return _BgnFailure(BgnErrorKind.shortInput, path, 'input ends: ${who.isEmpty ? '$bytes needed, ' : '$who$bytes, '}$rest left')
        .missing(n - rest, rest)
        .placedIn(this);
  }

  // the reader that is the next n bytes of this one
  _BgnReader range(int n, String path) {
    last = pos;
    final rest = data.length - pos;
    if (n < 0 || n > rest) {
      throw _failedRead(n, rest, path, 'the range needs ');
    }
    final r = _BgnReader.sub(Uint8List.sublistView(data, pos, pos + n), base < 0 ? -1 : base + pos);
    pos += n;
    return r;
  }

  // where the last read starts in the input of the outermost decode, or -1
  int at() => base < 0 ? -1 : base + last;

  // the input from here on, for the ranges at an offset of it
  _BgnReader whole() => _BgnReader.sub(data, base)
    ..pos = pos
    ..last = pos;

  // the reader that is n bytes at the offset start of this one, which is the whole
  // input; n null: all from there
  _BgnReader rangeAt(int start, int? n, String path) {
    final size = data.length - pos;
    if (start >= 0 && start <= size) {
      last = pos + start;
      final len = n ?? size - start;
      if (len >= 0 && len <= size - start) {
        return _BgnReader.sub(Uint8List.sublistView(data, last, last + len), base < 0 ? -1 : base + last);
      }
    } else {
      last = pos;
    }
    final what = 'subrange out of the input: ${n ?? 'all'} bytes at offset $start, but the input has $size';
    final end = start + (n ?? 0);
    if (start < 0 || (n ?? 0) < 0 || end < 0) {
      throw _BgnFailure(BgnErrorKind.invalid, path, what).placedIn(this);
    }
    throw _BgnFailure(BgnErrorKind.shortInput, path, what).missing(end - size, size - (last - pos)).inWholeInput(this);
  }

  // An unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
  int uint(int n, bool le, [String path = '']) {
    last = pos;
    final rest = data.length - pos;
    if (n > rest) {
      throw _failedRead(n, rest, path, '');
    }
    var v = 0;
    for (var i = 0; i < n; i++) {
      v = (v << 8) | data[pos + (le ? n - 1 - i : i)];
    }
    pos += n;
    return v;
  }

  int int_(int n, bool le, [String path = '']) {
    return uint(n, le, path).toSigned(n * 8);
  }

  double float(int n, bool le, [String path = '']) {
    final bits = uint(n, le, path);
    return n == 4 ? _Bgn.f32(bits) : _Bgn.f64(bits);
  }
}

class _BgnWriter {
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

  void float(double v, int n, bool le) {
    uint(n == 4 ? _Bgn.f32bits(v) : _Bgn.f64bits(v), n, le);
  }
}

abstract final class _Bgn {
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
      throw _BgnFailure.of('index $i is out of range: the length is $size');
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
      throw _BgnFailure.of('need $n bytes but the length is ${a.length}');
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

  static T unwrap<T>(T? x) => x ?? (throw _BgnFailure.of('the value is not set'));

  static T cast<T>(Object? x) => x is T ? x : throw _BgnFailure.of('the union field does not hold $T');

  // / and % round to zero, as in C
  static int div(int a, int b) => b == 0 ? throw _BgnFailure.of('division by zero') : a ~/ b;
  static int mod(int a, int b) => b == 0 ? throw _BgnFailure.of('division by zero') : a.remainder(b);

  // the order, the division and % of two u64
  static bool ult(int a, int b) => (a ^ 0x8000000000000000) < (b ^ 0x8000000000000000);
  static int udiv(int a, int b) {
    if (b == 0) {
      throw _BgnFailure.of('division by zero');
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

  // the integer of a float, toward zero
  static int f2i(double x) {
    if (!(x >= -9.2233720368547758e18 && x < 9.2233720368547758e18)) {
      throw _BgnFailure.of('$x does not fit in 64 bits');
    }
    return x.toInt();
  }

  static int f2u(double x) => x >= 9.2233720368547758e18 ? f2i(x - 9.2233720368547758e18) ^ 0x8000000000000000 : f2i(x);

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

  static double f16(int bits) {
    final sign = (bits & 0x8000) << 48, exponent = (bits >> 10) & 0x1f, fraction = bits & 0x3ff;
    if (exponent == 0) {
      final value = fraction / 16777216;
      return sign == 0 ? value : -value;
    }
    return f64(sign | ((exponent == 0x1f ? 0x7ff : exponent + 1008) << 52) | (fraction << 42));
  }

  // rounds to the nearest, and to even in the middle
  static int f16bits(double v) {
    final bits = f64bits(v), sign = (bits >> 48) & 0x8000;
    var rest = bits & 0x7fffffffffffffff;
    if (rest > 0x7ff0000000000000) {
      final fraction = (rest >> 42) & 0x3ff;
      return sign | 0x7c00 | (fraction == 0 ? 0x200 : fraction);
    }
    if (rest >= 0x40effe0000000000) {
      return sign | 0x7c00;
    }
    if (rest <= 0x3e60000000000000) {
      return sign;
    }
    var shift = 42;
    if (rest >= 0x3f10000000000000) {
      rest -= 0x3f00000000000000;
    } else {
      shift = 1051 - (rest >> 52);
      rest = (rest & 0xfffffffffffff) | 0x10000000000000;
    }
    return sign | ((rest + (1 << (shift - 1)) - 1 + ((rest >> shift) & 1)) >> shift);
  }

  static double toF16(double v) => f16(f16bits(v));

  // the f32 nearest to an integer: a double drops up to 11 bits of it, so they are kept as one bit first
  static int _sticky(int v) => v & 0x7ff == 0 ? v : (v & ~0x7ff) | 0x800;
  static double i2f32(int v) => toF32((v >= -0x20000000000000 && v <= 0x20000000000000 ? v : _sticky(v)).toDouble());
  static double u2f32(int v) => v >= 0 ? i2f32(v) : toF32(u2f(_sticky(v)));

  // the float of a u64
  static double u2f(int v) => v >= 0 ? v.toDouble() : ((v >>> 1) | (v & 1)).toDouble() * 2.0;

  static bool le() => Endian.host == Endian.little;
}
)DART";

}  // namespace CODEGEN_NAMESPACE
