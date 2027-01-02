/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // The runtime of the generated code, in the package of the file (ADR 0086). SystemVerilog has no
    // exception: a function that can fail returns a BgnError handle, and null when it did not fail.
    // The runtime does not call $fatal or $error (they stop the testbench of the user).
    inline constexpr std::string_view sv_runtime = R"SV(// the kinds of a failure
typedef enum int {
    BGN_SHORT_INPUT,   // the input ends too early: more input may decode
    BGN_INVALID,       // the input is wrong
    BGN_VALUE,         // a value of the object cannot be written
    BGN_SHORT_OUTPUT,  // the output is too short
    BGN_UNSUPPORTED    // the format needs what this code does not do
} bgn_error_kind;

// A size or an index of .bgn (usize): unsigned, as a length of 2^64 - 1 is one
typedef longint unsigned bgn_usize;

// "s" after a count that is not 1 (a `?:` of strings would give a byte of 0 for "")
function automatic string bgn_plural(longint n);
    if (n == 1) return "";
    return "s";
endfunction

// An index as it is: Verilator 5.054 fails inside (Internal: Unexpected Call) on a cast in the
// index of a queue in a loop (`q[(a - b) - longint'(c)]`), but not on a call
function automatic longint bgn_index(longint i);
    return i;
endfunction

// The base of the classes of the formats: a union field holds one of them
virtual class BgnAny;
endclass

// The failure of decode or encode.
// - kind: a bgn_error_kind
// - msg: the whole text, `<path>: <what>`
// - path: the names in the .bgn of where it failed (`Message.body`), or empty
// - offset: where the input ends or the wrong value is, in bytes from the start of the input,
//   or -1 when not known
// - needed: how many bytes more the input needs, or 0 when not known
class BgnError;
    bgn_error_kind kind;
    string msg;
    string path;
    longint offset;
    longint needed;

    function new(bgn_error_kind kind, string path, string what, longint offset = -1, longint needed = 0);
        this.kind = kind;
        this.path = path;
        this.msg = path == "" ? what : {path, ": ", what};
        this.offset = offset;
        this.needed = needed;
    endfunction

    function string kind_name();
        case (kind)
            BGN_SHORT_INPUT: return "short_input";
            BGN_INVALID: return "invalid";
            BGN_VALUE: return "value";
            BGN_SHORT_OUTPUT: return "short_output";
            default: return "unsupported";
        endcase
    endfunction
endclass

// The reader of the input: pos counts the bytes from the start of data.
// - bounded: more input cannot give the bytes after data (a range of a known length): its end is
//   wrong data, not a short input
// - base: where data starts in the input (for the offset of an error)
class BgnReader;
    byte unsigned data[$];
    longint pos;
    bit bounded;
    longint base;

    function new();
        pos = 0;
        bounded = 0;
        base = 0;
    endfunction

    // The reader of n bytes at offset from the position
    function BgnError sub(longint offset, longint n, string path, bit bounded, output BgnReader s);
        BgnError e;
        longint left;
        s = null;
        left = offset > remaining() ? 0 : remaining() - offset;
        if (offset < 0 || n < 0) begin
            e = new(BGN_INVALID, path, $sformatf("a length is negative: %0d", n), base + pos);
            return e;
        end
        if (offset > remaining() || n > left) begin
            if (this.bounded) e = new(BGN_INVALID, path, $sformatf("input ends: the range needs %0d byte%s, %0d left", n, bgn_plural(n), left), base + pos + offset);
            else e = new(BGN_SHORT_INPUT, path, $sformatf("input ends: the range needs %0d byte%s, %0d left", n, bgn_plural(n), left), base + pos + offset, n - left);
            return e;
        end
        s = new;
        for (longint i = 0; i < n; i++) s.data.push_back(data[pos + offset + i]);
        s.bounded = bounded;
        s.base = base + pos + offset;
        return null;
    endfunction

    // The reader of the next n bytes; this one goes after them
    function BgnError take(longint n, string path, output BgnReader s);
        BgnError e;
        e = sub(0, n, path, 1, s);
        if (e != null) return e;
        pos += n;
        return null;
    endfunction

    // The reader of the rest
    function BgnReader rest();
        BgnReader s;
        BgnError e;
        e = sub(0, remaining(), "", bounded, s);
        return s;
    endfunction

    function longint remaining();
        return longint'(data.size()) - pos;
    endfunction

    // An error if the input does not have n bytes more
    function BgnError need(longint n, string path);
        BgnError e;
        longint left;
        left = remaining();
        if (n < 0) begin
            e = new(BGN_INVALID, path, $sformatf("a length is negative: %0d", n), base + pos);
            return e;
        end
        if (n > left) begin
            if (bounded) e = new(BGN_INVALID, path, $sformatf("the range ends early: %0d byte%s needed, %0d left", n, bgn_plural(n), left), base + pos);
            else e = new(BGN_SHORT_INPUT, path, $sformatf("input ends: %0d byte%s needed, %0d left", n, bgn_plural(n), left), base + pos, n - left);
            return e;
        end
        return null;
    endfunction

    // The next byte; need() said that it is there
    function byte unsigned next();
        byte unsigned b;
        b = data[pos];
        pos++;
        return b;
    endfunction

    // An unsigned integer of n bytes (1 to 8)
    function BgnError read_uint(int n, bit little, string path, output longint unsigned value);
        BgnError e;
        value = 0;
        e = need(n, path);
        if (e != null) return e;
        for (int i = 0; i < n; i++) begin
            if (little) value |= longint'(data[pos + i]) << (8 * i);
            else value = (value << 8) | longint'(data[pos + i]);
        end
        pos += n;
        return null;
    endfunction
endclass

// The writer of the output
class BgnWriter;
    byte unsigned data[$];

    function void put(byte unsigned b);
        data.push_back(b);
    endfunction

    // An unsigned integer of n bytes (1 to 8): the low bytes of value
    function void write_uint(int n, bit little, longint unsigned value);
        for (int i = 0; i < n; i++) begin
            if (little) data.push_back(byte'(value >> (8 * i)));
            else data.push_back(byte'(value >> (8 * (n - 1 - i))));
        end
    endfunction
endclass
)SV";

}  // namespace CODEGEN_NAMESPACE
