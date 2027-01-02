/*license*/
#pragma once
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // The runtime of the generated code, in the package of the file (ADR 0086). SystemVerilog has no
    // exception: a function that can fail returns a BgnError handle, and null when it did not fail.
    // The runtime does not call $fatal or $error (they stop the testbench of the user).
    inline constexpr std::string_view sv_runtime = R"SV(// the kinds of a failure (ADR 0074)
typedef enum int {
    BGN_SHORT_INPUT,
    BGN_INVALID,
    BGN_VALUE,
    BGN_SHORT_OUTPUT,
    BGN_UNSUPPORTED
} bgn_error_kind;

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

// The reader of the input: pos counts the bytes from the start of data
class BgnReader;
    byte unsigned data[$];
    longint pos;

    function new();
        pos = 0;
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
            e = new(BGN_INVALID, path, $sformatf("a length is negative: %0d", n), pos);
            return e;
        end
        if (n > left) begin
            e = new(BGN_SHORT_INPUT, path, $sformatf("input ends: %0d byte%s needed, %0d left", n, n == 1 ? "" : "s", left), pos, n - left);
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
