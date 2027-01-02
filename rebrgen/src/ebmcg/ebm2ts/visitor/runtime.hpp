/*license*/
#pragma once
#include <string>
#include <string_view>

namespace CODEGEN_NAMESPACE {

    // What every generated file has before its formats: the error of a decode and of an encode.
    // Each file has its own class, so a program checks an error by e.name === "BgnError" (instanceof
    // knows the class of one file only), and the generated code of one file calls the methods of the
    // error of another one. The text between <% and %> is a type of TypeScript: ts_runtime() leaves
    // it out for JavaScript.
    constexpr std::string_view ts_runtime_source = R"TS(// The kinds of a BgnError
export const BgnErrorKind = {
    UNSPECIFIED: "unspecified",
    SHORT_INPUT: "short_input",
    INVALID: "invalid",
    VALUE: "value",
    SHORT_OUTPUT: "short_output",
    UNSUPPORTED: "unsupported",
}<% as const%>;
<%export type BgnErrorKind = (typeof BgnErrorKind)[keyof typeof BgnErrorKind];
type BgnIO = { view: DataView, offset: number };
%>
// For the generated code: where the last read of this file starts
let bgn_last_io<%: BgnIO | null%> = null;
let bgn_last = 0;

// An error of a decode or an encode. Check it by e.name === "BgnError": instanceof knows the class of
// one generated file only.
export class BgnError extends Error {
    kind<%: BgnErrorKind%>;
    /** The field, as "Message.body", or the format or the function. "" if it is not known. */
    <%readonly %>path<%: string%>;
    <%readonly %>what<%: string%>;
    /** Of a decode: where the read that failed starts, from the first byte of the view of the input.
     * For a check, where the last read before it starts. -1 if it is not known, and always -1 for an
     * encode. */
    offset = -1;
    /** Of a short_input or a short_output: with fewer bytes more than this the decode cannot get past
     * the field, or the encode has no room for it. 0 if it is not known. */
    needed = 0;
    // For the generated code: where the error is in the buffer _buf (-1: not known)
    _at = -1;
    _buf<%: ArrayBufferLike | null%> = null;
    _placed = false;
    _left = -1;
    _ofWholeInput = false;
    _ofEncode = false;

    constructor(kind<%: BgnErrorKind%>, path<%: string%>, what<%: string%>) {
        super(path === "" ? what : path + ": " + what);
        this.name = "BgnError";
        this.kind = kind;
        this.path = path;
        this.what = what;
    }

    _text()<%: void%> {
        const text = this.path === "" ? this.what : this.path + ": " + this.what;
        this.message = this.offset < 0 ? text : text + " (at offset " + this.offset + ")";
    }

    // For the generated code. Each changes this error and returns it, which is thrown again.

    /** the input ends: missing more bytes are needed where left bytes are left */
    bgnMissing(missing<%: number%>, left<%: number%>)<%: BgnError%> {
        this.needed = missing;
        this._left = left;
        return this;
    }

    /** the error passes io: the innermost one knows the place, and the outermost one gives the offset */
    bgnPlacedIn(io<%: BgnIO%>)<%: BgnError%> {
        if (this._ofEncode) {
            return this;
        }
        const v = io.view;
        if (!this._placed) {
            this._placed = true;
            if (this._left >= 0) {
                this._buf = v.buffer;
                this._at = v.byteOffset + v.byteLength - this._left;
            }
            else if (bgn_last_io !== null && bgn_last_io.view.buffer === v.buffer) {
                this._buf = v.buffer;
                this._at = bgn_last_io.view.byteOffset + bgn_last;
            }
        }
        if (this._buf === v.buffer && this._at >= v.byteOffset) {
            this.offset = this._at - v.byteOffset;
            this._text();
        }
        return this;
    }

    /** the bytes of a range of a known length are there: an end inside it is wrong data */
    bgnInRange(io<%: BgnIO%>)<%: BgnError%> {
        this.bgnPlacedIn(io);
        if (this.kind === BgnErrorKind.SHORT_INPUT && !this._ofWholeInput) {
            this.kind = BgnErrorKind.INVALID;
            this.needed = 0;
        }
        return this;
    }

    /** a range that is read at an offset of the whole input ends with it, also inside of another range */
    bgnInWholeInput(io<%: BgnIO%>)<%: BgnError%> {
        this.bgnPlacedIn(io);
        this._ofWholeInput = true;
        return this;
    }

    /** io is over bytes of a field, which start at the place at in buf of the input (buf null: not
     * known); fixed: they are all that is read from them */
    bgnInBytes(io<%: BgnIO%>, buf<%: ArrayBufferLike | null%>, at<%: number%>, fixed<%: boolean%>)<%: BgnError%> {
        this.bgnPlacedIn(io);
        if (!this._ofEncode && this._buf === io.view.buffer) {
            this._at = buf === null || this._at < 0 ? -1 : at + this._at - io.view.byteOffset;
            this._buf = buf;
            this.offset = -1;
            this._text();
        }
        this._ofWholeInput = false; // they are the whole input of what is read from them
        return fixed ? this.bgnInRange(io) : this;
    }

    /** the bytes an output range has room for are fewer than those written into it */
    bgnOverRange()<%: BgnError%> {
        if (this.kind === BgnErrorKind.SHORT_OUTPUT) {
            this.kind = BgnErrorKind.VALUE;
            this.needed = 0;
        }
        return this;
    }

    /** an encode has no input that could be wrong or go on */
    bgnInEncode()<%: BgnError%> {
        this._ofEncode = true;
        if (this.kind === BgnErrorKind.INVALID || this.kind === BgnErrorKind.SHORT_INPUT) {
            this.kind = BgnErrorKind.VALUE;
            this.needed = 0;
        }
        this.offset = -1;
        this._text();
        return this;
    }
}

// For the generated code: n bytes cannot be read from io (the input ends, or n is not a length)
function bgn_failed_read(io<%: BgnIO%>, n<%: number%>, path<%: string%>, who<%: string%>)<%: BgnError%> {
    const rest = io.view.byteLength - io.offset;
    let e<%: BgnError%>;
    if (n < 0) {
        e = new BgnError(BgnErrorKind.INVALID, path, "length out of range: " + n);
    }
    else {
        const bytes = n + (n === 1 ? " byte" : " bytes");
        e = new BgnError(BgnErrorKind.SHORT_INPUT, path, "input ends: " + (who === "" ? bytes + " needed, " : who + bytes + ", ") + rest + " left");
        e.needed = n - rest;
    }
    e._placed = true;
    e._buf = io.view.buffer;
    e._at = io.view.byteOffset + io.offset;
    return e;
}

// For the generated code: the range of n bytes at the offset start of the whole input (n null: all from
// there) is not in it
function bgn_range_out(whole<%: BgnIO%>, start<%: number%>, n<%: number | null%>, path<%: string%>)<%: BgnError%> {
    const size = whole.view.byteLength - whole.offset;
    const what = "subrange out of the input: " + (n === null ? "all" : n) + " bytes at offset " + start + ", but the input has " + size;
    const end = start + (n === null ? 0 : n);
    const wrong = start < 0 || (n !== null && n < 0) || end < 0;
    const e = new BgnError(wrong ? BgnErrorKind.INVALID : BgnErrorKind.SHORT_INPUT, path, what);
    e._placed = true;
    e._buf = whole.view.buffer;
    e._at = whole.view.byteOffset + whole.offset + (start >= 0 && start <= size ? start : 0);
    if (!wrong) {
        e.needed = end - size;
        e._ofWholeInput = true;
    }
    return e;
}

// For the generated code: io has no room for n bytes
function bgn_short_output(io<%: BgnIO%>, n<%: number%>, path<%: string%>)<%: BgnError%> {
    const rest = io.view.byteLength - io.offset;
    const e = new BgnError(BgnErrorKind.SHORT_OUTPUT, path, "output ends: " + n + (n === 1 ? " byte" : " bytes") + " needed, " + rest + " left");
    e.needed = n - rest;
    return e;
}

// For the generated code: a BgnError, of this file or of another one
function bgn_is_error(e<%: unknown%>)<%: e is BgnError%> {
    return e instanceof Error && e.name === "BgnError";
}

)TS";

    // the runtime of TypeScript, or of JavaScript without the types
    inline std::string ts_runtime(bool is_js) {
        std::string out;
        std::string_view src = ts_runtime_source;
        while (!src.empty()) {
            auto begin = src.find("<%");
            if (begin == src.npos) {
                out += src;
                break;
            }
            out += src.substr(0, begin);
            auto end = src.find("%>", begin);
            if (!is_js) {
                out += src.substr(begin + 2, end - begin - 2);
            }
            src = src.substr(end + 2);
        }
        return out;
    }

}  // namespace CODEGEN_NAMESPACE
