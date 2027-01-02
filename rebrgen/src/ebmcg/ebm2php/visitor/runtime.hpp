/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has after its namespace line. Two files of the same namespace
    // both have it: the classes are declared by the first one that is loaded.
    // A byte array ([n]u8, []u8) is a string, and other arrays are arrays of their elements.
    // An integer is the int of PHP (64 bits, signed): a u64 is its bits in one.
    constexpr std::string_view php_runtime = R"(if (!\class_exists(BgnReader::class, false)) {
    /**
     * A failure of a decode or an encode. A program tells failures apart by kind() (getCode() is
     * the same as an int); the text can change. new BgnError($message) is a failure of kind UNSPECIFIED.
     */
    final class BgnError extends \RuntimeException
    {
        /** not known */
        public const UNSPECIFIED = 'unspecified';
        /** the input ends too early: with more bytes the decode can succeed */
        public const SHORT_INPUT = 'short_input';
        /** the input is wrong, or ends too early inside a range of a known length */
        public const INVALID = 'invalid';
        /** a value cannot be written */
        public const VALUE = 'value';
        /** there is no room to write to (not in PHP: the output grows) */
        public const SHORT_OUTPUT = 'short_output';
        /** the generated code cannot do it */
        public const UNSUPPORTED = 'unsupported';
        private const CODES = [
            self::UNSPECIFIED => 0, self::SHORT_INPUT => 1, self::INVALID => 2,
            self::VALUE => 3, self::SHORT_OUTPUT => 4, self::UNSUPPORTED => 5,
        ];

        private string $bgnKind = self::UNSPECIFIED;
        private string $bgnPath = '';
        private string $what;
        private int $bgnOffset = -1;
        private int $bgnNeeded = 0;
        private int $left = -1;
        private bool $placed = false;
        private bool $ofWholeInput = false;

        public function __construct(string $message = '', ?\Throwable $previous = null)
        {
            parent::__construct($message, 0, $previous);
            $this->what = $message;
        }

        /** @internal for the generated code */
        public static function make(string $kind, string $path, string $what): self
        {
            $e = new self($path === '' ? $what : "$path: $what");
            $e->bgnKind = $kind;
            $e->code = self::CODES[$kind];
            $e->bgnPath = $path;
            $e->what = $what;
            return $e;
        }

        /** One of the constants: SHORT_INPUT, INVALID, VALUE, SHORT_OUTPUT, UNSUPPORTED or UNSPECIFIED */
        public function kind(): string
        {
            return $this->bgnKind;
        }

        /** The field, as "Message.body", or the format or the function. '' if it is not known. */
        public function path(): string
        {
            return $this->bgnPath;
        }

        /**
         * Of a decode: where the read that failed starts, from the first byte of the string (also with an
         * offset to decode()). For a check, where the last read before it starts. -1 if it is not known, and
         * always -1 for an encode.
         */
        public function offset(): int
        {
            return $this->bgnOffset;
        }

        /** Of a SHORT_INPUT: with fewer bytes more than this the decode cannot get past the field. 0 if it is not known. */
        public function needed(): int
        {
            return $this->bgnNeeded;
        }

        // The methods below change this error and return it: the one that is thrown again keeps its
        // previous exception and its trace.

        /** @internal the input ends: missing more bytes are needed where left bytes are left */
        public function missing(int $missing, int $left): self
        {
            $this->bgnNeeded = $missing;
            $this->left = $left;
            return $this;
        }

        /** @internal r is the innermost reader that the error passes: only it knows the place */
        public function placedIn(BgnReader $r): self
        {
            if ($this->placed) {
                return $this;
            }
            $this->placed = true;
            if ($r->base >= 0) {
                $this->bgnOffset = $r->base + ($this->left < 0 ? $r->last : \strlen($r->data) - $this->left);
                $this->message = ($this->bgnPath === '' ? $this->what : "$this->bgnPath: $this->what") . ' (at offset ' . $this->bgnOffset . ')';
            }
            return $this;
        }

        /** @internal the bytes of a range of a known length are there: an end inside it is wrong data */
        public function inRange(BgnReader $r): self
        {
            $this->placedIn($r);
            if ($this->bgnKind === self::SHORT_INPUT && !$this->ofWholeInput) {
                $this->setKind(self::INVALID);
            }
            return $this;
        }

        /** @internal a range that is read at an offset of the whole input ends with it, also inside of another range */
        public function inWholeInput(BgnReader $r): self
        {
            $this->placedIn($r);
            $this->ofWholeInput = true;
            return $this;
        }

        /** @internal $r has the bytes of a field (`input = data`): they are the whole input of what is read from them */
        public function inBytes(BgnReader $r, bool $fixed): self
        {
            $this->ofWholeInput = false;
            return $fixed ? $this->inRange($r) : $this->placedIn($r);
        }

        /** @internal an encode has no input that could be wrong or go on */
        public function inEncode(): self
        {
            $this->placed = true;
            if ($this->bgnKind === self::INVALID || $this->bgnKind === self::SHORT_INPUT) {
                $this->setKind(self::VALUE);
            }
            return $this;
        }

        private function setKind(string $kind): void
        {
            $this->bgnKind = $kind;
            $this->code = self::CODES[$kind];
            $this->bgnNeeded = 0;
        }
    }

    final class BgnReader
    {
        public int $pos;
        /** @internal where the last read starts in data */
        public int $last;

        /** base: where data[0] is in the input of the outermost decode, -1 if it is not known (for the generated code) */
        public function __construct(public string $data, int $pos = 0, public int $base = 0)
        {
            if ($pos < 0 || $pos > \strlen($data)) {
                throw new \InvalidArgumentException("the offset $pos is not in the string");
            }
            $this->pos = $pos;
            $this->last = $pos;
        }

        public function read(int $n, string $path = '', string $who = ''): string
        {
            $this->last = $this->pos;
            $rest = \strlen($this->data) - $this->pos;
            if ($n < 0 || $n > $rest) {
                throw $this->failedRead($n, $rest, $path, $who);
            }
            $s = \substr($this->data, $this->pos, $n);
            $this->pos += $n;
            return $s;
        }

        private function failedRead(int $n, int $rest, string $path, string $who): BgnError
        {
            if ($n < 0) {
                return BgnError::make(BgnError::INVALID, $path, "length out of range: $n")->placedIn($this);
            }
            $bytes = "$n " . ($n === 1 ? 'byte' : 'bytes');
            return BgnError::make(BgnError::SHORT_INPUT, $path, 'input ends: ' . ($who === '' ? "$bytes needed, " : "$who$bytes, ") . "$rest left")
                ->missing($n - $rest, $rest)->placedIn($this);
        }

        /** @internal the reader that is the next n bytes of this one */
        public function range(int $n, string $path): self
        {
            $this->last = $this->pos;
            $rest = \strlen($this->data) - $this->pos;
            if ($n < 0 || $n > $rest) {
                throw $this->failedRead($n, $rest, $path, 'the range needs ');
            }
            $r = new self(\substr($this->data, $this->pos, $n), 0, $this->base < 0 ? -1 : $this->base + $this->pos);
            $this->pos += $n;
            return $r;
        }

        /** @internal where the last read starts in the input of the outermost decode, or -1 */
        public function at(): int
        {
            return $this->base < 0 ? -1 : $this->base + $this->last;
        }

        /** @internal the input from here on, for the ranges at an offset of it */
        public function whole(): self
        {
            return new self($this->data, $this->pos, $this->base);
        }

        /** @internal the reader that is n bytes at the offset start of this one, which is the whole input; n null: all from there */
        public function rangeAt(int $start, ?int $n, string $path): self
        {
            $size = \strlen($this->data) - $this->pos;
            if ($start >= 0 && $start <= $size) {
                $this->last = $this->pos + $start;
                $len = $n ?? $size - $start;
                if ($len >= 0 && $len <= $size - $start) {
                    return new self(\substr($this->data, $this->last, $len), 0, $this->base < 0 ? -1 : $this->base + $this->last);
                }
            } else {
                $this->last = $this->pos;
            }
            $what = 'subrange out of the input: ' . ($n ?? 'all') . " bytes at offset $start, but the input has $size";
            $end = $start + ($n ?? 0);
            if ($start < 0 || ($n ?? 0) < 0 || !\is_int($end) || $end < 0) {
                throw BgnError::make(BgnError::INVALID, $path, $what)->placedIn($this);
            }
            throw BgnError::make(BgnError::SHORT_INPUT, $path, $what)->missing($end - $size, $size - ($this->last - $this->pos))->inWholeInput($this);
        }

        public function remaining(): int
        {
            return \strlen($this->data) - $this->pos;
        }

        // An unsigned integer of n bytes (1 to 8): one of 8 bytes is its bits
        public function uint(int $n, bool $le, string $path = ''): int
        {
            $s = $this->read($n, $path);
            if ($le) {
                $s = \strrev($s);
            }
            $v = 0;
            for ($i = 0; $i < $n; $i++) {
                $v = ($v << 8) | \ord($s[$i]);
            }
            return $v;
        }

        public function int(int $n, bool $le, string $path = ''): int
        {
            $v = $this->uint($n, $le, $path);
            if ($n < 8 && ($v >> ($n * 8 - 1)) !== 0) {
                $v -= 1 << ($n * 8);
            }
            return $v;
        }

        public function float(int $n, bool $le, string $path = ''): float
        {
            $s = $this->read($n, $path);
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
        public static function checkUint(int $v, int $n, string $path = ''): void
        {
            if ($v < 0 || ($v >> $n) !== 0) {
                throw BgnError::make(BgnError::VALUE, $path, "$v does not fit in u$n");
            }
        }

        public static function checkInt(int $v, int $n, string $path = ''): void
        {
            $limit = 1 << ($n - 1);
            if ($v < -$limit || $v >= $limit) {
                throw BgnError::make(BgnError::VALUE, $path, "$v does not fit in i$n");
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
                throw new BgnError("$x does not fit in 64 bits");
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
