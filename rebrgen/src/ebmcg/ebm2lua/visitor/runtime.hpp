/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file starts with. The index of an array is 0 from the first element, as
    // in .bgn: these functions check it and add the 1 of Lua.
    // A byte array ([n]u8, []u8) is a string, and other arrays are tables of their elements.
    constexpr std::string_view lua_runtime = R"LUA(-- The generated code reaches the global variables only through these
local string, table, math, error, type, tostring, setmetatable, getmetatable = string, table, math, error, type, tostring, setmetatable, getmetatable

local _bgn = {}

-- An error of a decode or an encode (ADR 0074): kind ("SHORT_INPUT", "INVALID", "VALUE",
-- "SHORT_OUTPUT", "UNSUPPORTED", "UNSPECIFIED"), path (the names of the .bgn, or ""), what, offset
-- (from the start of the input, or nil) and needed (the bytes that are missing, or 0).
-- tostring gives "<path>: <what>".
local Error = {}
Error.__index = Error
Error.__tostring = function(e)
    local text = e.path ~= "" and e.path .. ": " .. e.what or e.what
    if e.offset then
        text = text .. " (at offset " .. e.offset .. ")"
    end
    return text
end
_bgn.Error = Error

function _bgn.fail(kind, path, what, offset, needed)
    error(setmetatable({ kind = kind, path = path, what = what, offset = offset, needed = needed or 0 }, Error), 0)
end

local Reader = {}
Reader.__index = Reader

-- a short input where the reader r is: wrong data if r is a range of a known length
function _bgn.short(r, path, what, needed)
    if r.bounded then
        _bgn.fail("INVALID", path, what, r:offset())
    end
    _bgn.fail("SHORT_INPUT", path, what, r:offset(), needed)
end

-- pos: where to start, 1 for the first byte
function _bgn.reader(data, pos)
    if type(data) ~= "string" then
        error("decode takes a string, not a " .. type(data), 3)
    end
    pos = pos or 1
    if math.type(pos) ~= "integer" or pos < 1 or pos > #data + 1 then
        error("the position " .. tostring(pos) .. " is not in the string", 3)
    end
    return setmetatable({ data = data, pos = pos - 1, base = 0, bounded = false }, Reader)
end

-- the reader of a range: a Reader that take made, or bytes that were read (`x :T(input = data)`),
-- which more input does not change. base: where data starts in the input (nil if not known);
-- bounded: false where the range goes to the end of the input.
function _bgn.range(data, base, bounded)
    if getmetatable(data) == Reader then
        return data
    end
    return setmetatable({ data = data, pos = 0, base = base, bounded = bounded ~= false }, Reader)
end

-- where the reader is, from the start of the input (nil if it reads bytes that were read)
function Reader:offset()
    return self.base and self.base + self.pos
end

local function need(self, n, path)
    local rest = #self.data - self.pos
    if math.type(n) ~= "integer" or n < 0 then
        _bgn.fail("INVALID", path or "", "a length is negative: " .. tostring(n), self:offset())
    end
    if n > rest then
        if self.bounded then
            -- more input does not help: the range has its length
            _bgn.fail("INVALID", path or "", string.format("the range ends early: %d bytes needed, %d left", n, rest), self:offset())
        end
        _bgn.fail("SHORT_INPUT", path or "", string.format("input ends: %d bytes needed, %d left", n, rest), self:offset(), n - rest)
    end
end

function Reader:read(n, path)
    need(self, n, path)
    local s = string.sub(self.data, self.pos + 1, self.pos + n)
    self.pos = self.pos + n
    return s
end

-- the reader of the next n bytes, a range of a known length
function Reader:take(n, path, bounded)
    need(self, n, path)
    local sub = setmetatable({ data = string.sub(self.data, self.pos + 1, self.pos + n), pos = 0, base = self:offset(), bounded = bounded ~= false }, Reader)
    self.pos = self.pos + n
    return sub
end

-- the reader of the rest of the bytes: it ends where this reader ends
function Reader:take_rest(n, path)
    return self:take(n, path, self.bounded)
end

-- the reader of the rest of the input: more input may help
function Reader:take_open(n, path)
    return self:take(n, path, false)
end

function Reader:remaining()
    return #self.data - self.pos
end

local Writer = {}
Writer.__index = Writer

function _bgn.writer()
    return setmetatable({ parts = {}, size = 0 }, Writer)
end

function Writer:write(s)
    local parts = self.parts
    parts[#parts + 1] = s
    self.size = self.size + #s
end

function Writer:result()
    return table.concat(self.parts)
end

local function check_index(a, i, level)
    if math.type(i) ~= "integer" or i < 0 or i >= #a then
        _bgn.fail("UNSPECIFIED", "", string.format("index %s is out of range: the length is %d", tostring(i), #a))
    end
end

function _bgn.at(a, i)
    check_index(a, i, 2)
    if type(a) == "string" then
        return string.byte(a, i + 1)
    end
    return a[i + 1]
end

-- returns the array: a byte array is a new string
function _bgn.set(a, i, v)
    check_index(a, i, 2)
    if type(a) == "string" then
        return string.sub(a, 1, i) .. string.char(v) .. string.sub(a, i + 2)
    end
    a[i + 1] = v
    return a
end

-- returns the array: a byte array is a new string
function _bgn.push(a, v)
    if type(a) == "string" then
        return a .. string.char(v)
    end
    a[#a + 1] = v
    return a
end

-- the first n bytes, to write
function _bgn.head(a, n)
    if math.type(n) ~= "integer" or n < 0 or n > #a then
        _bgn.fail("VALUE", "", string.format("need %s bytes but the length is %d", tostring(n), #a))
    end
    return string.sub(a, 1, n)
end

function _bgn.fill(n, make)
    local t = {}
    for i = 1, n do
        t[i] = make()
    end
    return t
end

function _bgn.copy(a)
    if type(a) == "string" then
        return a
    end
    return table.move(a, 1, #a, 1, {})
end

function _bgn.int(x)
    if math.type(x) ~= "integer" then
        error("not an integer: " .. tostring(x), 2)
    end
    return x
end

function _bgn.float(x)
    if type(x) ~= "number" then
        error("not a number: " .. tostring(x), 2)
    end
    return x + 0.0
end

-- the float of the bits of an f16
function _bgn.f16(bits)
    local sign, exponent, fraction = (bits & 0x8000) << 48, (bits >> 10) & 0x1f, bits & 0x3ff
    if exponent == 0 then
        local value = fraction * 2.0 ^ -24
        return sign == 0 and value or -value
    end
    exponent = exponent == 0x1f and 0x7ff or exponent + 1008
    return (string.unpack("<d", string.pack("<i8", sign | (exponent << 52) | (fraction << 42))))
end

-- the bits of an f16: rounds to the nearest, and to even in the middle
function _bgn.f16bits(value)
    local bits = string.unpack("<i8", string.pack("<d", value))
    local sign, rest = (bits >> 48) & 0x8000, bits & 0x7fffffffffffffff
    if rest > 0x7ff0000000000000 then
        local fraction = (rest >> 42) & 0x3ff
        return sign | 0x7c00 | (fraction == 0 and 0x200 or fraction)
    end
    if rest >= 0x40effe0000000000 then
        return sign | 0x7c00
    end
    if rest <= 0x3e60000000000000 then
        return sign
    end
    local shift = 42
    if rest >= 0x3f10000000000000 then
        rest = rest - 0x3f00000000000000
    else
        shift = 1051 - (rest >> 52)
        rest = (rest & 0xfffffffffffff) | 0x10000000000000
    end
    return sign | ((rest + (1 << (shift - 1)) - 1 + ((rest >> shift) & 1)) >> shift)
end

-- the f32 and the f16 nearest to a float
function _bgn.toF32(v)
    return (string.unpack("<f", string.pack("<f", v)))
end

function _bgn.toF16(v)
    return _bgn.f16(_bgn.f16bits(v))
end

-- the integer of a float, toward zero
function _bgn.f2i(x)
    if not (x >= -0x1p63 and x < 0x1p63) then
        error(string.format("%s does not fit in 64 bits", x), 2)
    end
    return math.tointeger(x < 0 and math.ceil(x) or math.floor(x))
end

function _bgn.f2u(x)
    if x >= 0x1p63 then
        return _bgn.f2i(x - 0x1p63) ~ math.mininteger
    end
    return _bgn.f2i(x)
end

-- the float of a u64
function _bgn.u2f(v)
    if v >= 0 then
        return v + 0.0
    end
    return ((v >> 1) | (v & 1)) * 2.0
end

-- the f32 nearest to an integer: a float drops up to 11 bits of it, so they are kept as one bit first
local function sticky(v)
    return v & 0x7ff == 0 and v or (v & ~0x7ff) | 0x800
end

function _bgn.i2f32(v)
    if v < -0x20000000000000 or v > 0x20000000000000 then
        v = sticky(v)
    end
    return _bgn.toF32(v + 0.0)
end

function _bgn.u2f32(v)
    return v >= 0 and _bgn.i2f32(v) or _bgn.toF32(_bgn.u2f(sticky(v)))
end

-- the division of two signed integers, toward zero (`//` rounds down)
function _bgn.idiv(a, b)
    local q = a // b
    if q < 0 and q * b ~= a then
        q = q + 1
    end
    return q
end

-- the division of two u64
function _bgn.udiv(a, b)
    if b == 0 then
        _bgn.fail("UNSPECIFIED", "", "division by zero")
    end
    if b < 0 then
        return math.ult(a, b) and 0 or 1
    end
    local q = ((a >> 1) // b) << 1
    if not math.ult(a - q * b, b) then
        q = q + 1
    end
    return q
end

function _bgn.umod(a, b)
    return a - _bgn.udiv(a, b) * b
end

-- a value that is written in n bits (n < 64)
function _bgn.check_uint(v, n)
    if math.type(v) ~= "integer" or math.ult((1 << n) - 1, v) then
        _bgn.fail("VALUE", "", string.format("%s does not fit in u%d", tostring(v), n))
    end
end

function _bgn.check_int(v, n)
    local limit = 1 << (n - 1)
    if math.type(v) ~= "integer" or v < -limit or v >= limit then
        _bgn.fail("VALUE", "", string.format("%s does not fit in i%d", tostring(v), n))
    end
end

-- >> of a signed integer
function _bgn.sar(a, n)
    if n >= 63 then
        return a < 0 and -1 or 0
    end
    return a // (1 << n)
end
)LUA";

}  // namespace CODEGEN_NAMESPACE
