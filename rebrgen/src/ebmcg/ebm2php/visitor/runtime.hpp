/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has after its namespace line. Two files of the same namespace
    // both have it: the classes are declared by the first one that is loaded.
    // A byte array ([n]u8, []u8) is a string, and other arrays are arrays of their elements.
    // An integer is the int of PHP (64 bits, signed): a u64 is its bits in one.
    constexpr std::string_view php_runtime = R"(if (!\class_exists(BgnReader::class, false)) {
    final class BgnReader
    {
        public int $pos;

        public function __construct(public string $data, int $pos = 0)
        {
            if ($pos < 0 || $pos > \strlen($data)) {
                throw new \InvalidArgumentException("the offset $pos is not in the string");
            }
            $this->pos = $pos;
        }

        public function read(int $n): string
        {
            $rest = \strlen($this->data) - $this->pos;
            if ($n < 0 || $n > $rest) {
                throw new \RuntimeException("unexpected EOF: need $n bytes but got $rest");
            }
            $s = \substr($this->data, $this->pos, $n);
            $this->pos += $n;
            return $s;
        }

        public function remaining(): int
        {
            return \strlen($this->data) - $this->pos;
        }

        // An unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
        public function uint(int $n, bool $le): int
        {
            $s = $this->read($n);
            if ($le) {
                $s = \strrev($s);
            }
            $v = 0;
            for ($i = 0; $i < $n; $i++) {
                $v = ($v << 8) | \ord($s[$i]);
            }
            return $v;
        }

        public function int(int $n, bool $le): int
        {
            $v = $this->uint($n, $le);
            if ($n < 8 && ($v >> ($n * 8 - 1)) !== 0) {
                $v -= 1 << ($n * 8);
            }
            return $v;
        }

        public function float(int $n, bool $le): float
        {
            $s = $this->read($n);
            return \unpack($n === 4 ? ($le ? 'g' : 'G') : ($le ? 'e' : 'E'), $s)[1];
        }
    }

    final class BgnWriter
    {
        public string $data = '';

        public function write(string $s): void
        {
            $this->data .= $s;
        }

        public function size(): int
        {
            return \strlen($this->data);
        }

        public function uint(int $v, int $n, bool $le): void
        {
            if ($n < 8 && ($v < 0 || ($v >> ($n * 8)) !== 0)) {
                throw new \RangeException("$v does not fit in u" . ($n * 8));
            }
            $this->bits($v, $n, $le);
        }

        public function int(int $v, int $n, bool $le): void
        {
            if ($n < 8) {
                $limit = 1 << ($n * 8 - 1);
                if ($v < -$limit || $v >= $limit) {
                    throw new \RangeException("$v does not fit in i" . ($n * 8));
                }
            }
            $this->bits($v, $n, $le);
        }

        private function bits(int $v, int $n, bool $le): void
        {
            $s = '';
            for ($i = 0; $i < $n; $i++) {
                $s .= \chr($v & 0xff);
                $v >>= 8;
            }
            $this->data .= $le ? $s : \strrev($s);
        }

        public function float(float $v, int $n, bool $le): void
        {
            $this->data .= \pack($n === 4 ? ($le ? 'g' : 'G') : ($le ? 'e' : 'E'), $v);
        }
    }

    final class Bgn
    {
        private static function check(array|string $a, int $i): void
        {
            $len = \is_string($a) ? \strlen($a) : \count($a);
            if ($i < 0 || $i >= $len) {
                throw new \OutOfRangeException("index $i is out of range: the length is $len");
            }
        }

        public static function at(array|string $a, int $i): mixed
        {
            self::check($a, $i);
            return \is_string($a) ? \ord($a[$i]) : $a[$i];
        }

        // The index, to assign to the element
        public static function idx(array|string $a, int $i): int
        {
            self::check($a, $i);
            return $i;
        }

        public static function chr(int $v): string
        {
            if ($v < 0 || $v > 0xff) {
                throw new \RangeException("$v does not fit in u8");
            }
            return \chr($v);
        }

        // the first n bytes, to write
        public static function head(string $a, int $n): string
        {
            $len = \strlen($a);
            if ($n < 0 || $n > $len) {
                throw new \RangeException("need $n bytes but the length is $len");
            }
            return \substr($a, 0, $n);
        }

        public static function fill(int $n, callable $make): array
        {
            $a = [];
            for ($i = 0; $i < $n; $i++) {
                $a[] = $make();
            }
            return $a;
        }

        public static function int(int|float $x): int
        {
            if (\is_float($x)) {
                throw new \RangeException("not an integer: $x");
            }
            return $x;
        }

        // the value of an enum member, or the integer that is not one
        public static function ev(\BackedEnum|int $x): int
        {
            return \is_int($x) ? $x : $x->value;
        }

        // the member of a backed enum of the integer, or the integer that is not a value of one
        public static function enum(string $enum, \BackedEnum|int $v): \BackedEnum|int
        {
            return \is_int($v) ? ($enum::tryFrom($v) ?? $v) : $v;
        }

        // + - * of 64 bits: the low 64 bits of the result, which PHP would make a float
        public static function add(int $a, int $b): int
        {
            $lo = ($a & 0xffffffff) + ($b & 0xffffffff);
            $hi = (($a >> 32) + ($b >> 32) + ($lo >> 32)) & 0xffffffff;
            return ($hi << 32) | ($lo & 0xffffffff);
        }

        public static function sub(int $a, int $b): int
        {
            return self::add($a, self::add(~$b, 1));
        }

        public static function mul(int $a, int $b): int
        {
            $r = $a * $b;
            if (\is_int($r)) {
                return $r;
            }
            // by 16 bits
            $r = 0;
            for ($i = 0; $i < 4; $i++) {
                $ai = ($a >> ($i * 16)) & 0xffff;
                for ($j = 0; $i + $j < 4; $j++) {
                    $r = self::add($r, ($ai * (($b >> ($j * 16)) & 0xffff)) << (($i + $j) * 16));
                }
            }
            return $r;
        }

        // the order of two u64
        public static function ult(int $a, int $b): bool
        {
            return ($a ^ \PHP_INT_MIN) < ($b ^ \PHP_INT_MIN);
        }

        public static function udiv(int $a, int $b): int
        {
            if ($b === 0) {
                throw new \DivisionByZeroError("division by zero");
            }
            if ($a >= 0 && $b > 0) {
                return \intdiv($a, $b);
            }
            if ($b < 0) {
                return self::ult($a, $b) ? 0 : 1;
            }
            $q = \intdiv(($a >> 1) & \PHP_INT_MAX, $b) << 1;
            if (!self::ult(self::sub($a, self::mul($q, $b)), $b)) {
                $q++;
            }
            return $q;
        }

        public static function umod(int $a, int $b): int
        {
            return self::sub($a, self::mul(self::udiv($a, $b), $b));
        }

        // >> of a u64
        public static function shr(int $a, int $n): int
        {
            if ($n >= 64) {
                return 0;
            }
            if ($n === 0) {
                return $a;
            }
            return ($a >> $n) & (\PHP_INT_MAX >> ($n - 1));
        }

        // a value that is written in n bits (n < 64): a check of the generated code, as an error report
        public static function checkUint(int $v, int $n): void
        {
            if ($v < 0 || ($v >> $n) !== 0) {
                throw new \RuntimeException("$v does not fit in u$n");
            }
        }

        public static function checkInt(int $v, int $n): void
        {
            $limit = 1 << ($n - 1);
            if ($v < -$limit || $v >= $limit) {
                throw new \RuntimeException("$v does not fit in i$n");
            }
        }

        // the float of the bits of an f32 or an f64, and the bits of the float
        public static function f32(int $bits): float
        {
            return \unpack('g', \pack('V', $bits))[1];
        }

        public static function f64(int $bits): float
        {
            return \unpack('e', \pack('P', $bits))[1];
        }

        public static function f32bits(float $v): int
        {
            return \unpack('V', \pack('g', $v))[1];
        }

        public static function f64bits(float $v): int
        {
            return \unpack('P', \pack('e', $v))[1];
        }

        public static function f16(int $bits): float
        {
            $sign = ($bits & 0x8000) << 48;
            $exponent = ($bits >> 10) & 0x1f;
            $fraction = $bits & 0x3ff;
            if ($exponent === 0) {
                $value = $fraction * 2.0 ** -24;
                return $sign === 0 ? $value : -$value;
            }
            $exponent = $exponent === 0x1f ? 0x7ff : $exponent + 1008;
            return self::f64($sign | ($exponent << 52) | ($fraction << 42));
        }

        // rounds to the nearest, and to even in the middle
        public static function f16bits(float $v): int
        {
            $bits = self::f64bits($v);
            $sign = ($bits >> 48) & 0x8000;
            $rest = $bits & \PHP_INT_MAX;
            if ($rest > 0x7ff0000000000000) {
                return $sign | 0x7c00 | ((($rest >> 42) & 0x3ff) ?: 0x200);
            }
            if ($rest >= 0x40effe0000000000) {
                return $sign | 0x7c00;
            }
            if ($rest <= 0x3e60000000000000) {
                return $sign;
            }
            $shift = 42;
            if ($rest >= 0x3f10000000000000) {
                $rest -= 0x3f00000000000000;
            } else {
                $shift = 1051 - ($rest >> 52);
                $rest = ($rest & 0xfffffffffffff) | 0x10000000000000;
            }
            return $sign | (($rest + (1 << ($shift - 1)) - 1 + (($rest >> $shift) & 1)) >> $shift);
        }

        // the float of a u64
        public static function u2f(int $v): float
        {
            return $v >= 0 ? (float)$v : (float)((($v >> 1) & \PHP_INT_MAX) | ($v & 1)) * 2.0;
        }

        // the integer of a float, toward zero
        public static function f2i(float $x): int
        {
            if (!($x >= -9.2233720368547758e18 && $x < 9.2233720368547758e18)) {
                throw new \RuntimeException("$x does not fit in 64 bits");
            }
            return (int)$x;
        }

        public static function f2u(float $x): int
        {
            return $x >= 9.2233720368547758e18 ? self::f2i($x - 9.2233720368547758e18) ^ \PHP_INT_MIN : self::f2i($x);
        }

        // the f32 and the f16 nearest to v
        public static function toF32(float $v): float
        {
            return self::f32(self::f32bits($v));
        }

        public static function toF16(float $v): float
        {
            return self::f16(self::f16bits($v));
        }

        // the f32 nearest to an integer: a float drops up to 11 bits of it, so they are kept as one bit first
        private static function sticky(int $v): int
        {
            return ($v & 0x7ff) === 0 ? $v : ($v & ~0x7ff) | 0x800;
        }

        public static function i2f32(int $v): float
        {
            return self::toF32((float)($v >= -0x20000000000000 && $v <= 0x20000000000000 ? $v : self::sticky($v)));
        }

        public static function u2f32(int $v): float
        {
            return $v >= 0 ? self::i2f32($v) : self::toF32(self::u2f(self::sticky($v)));
        }

        public static function le(): bool
        {
            return \pack('S', 1) === "\x01\x00";
        }
    }
}
)";

}  // namespace CODEGEN_NAMESPACE
