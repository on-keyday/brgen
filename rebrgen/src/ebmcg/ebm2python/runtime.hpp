/*license*/
#pragma once
#include <string_view>

namespace ebm2python {
    // At the start of every generated file
    constexpr std::string_view python_runtime = R"PYTHON(class BgnError(Exception):
    """A failure of a decode or an encode. A program tells failures apart by kind; the text can change.

    kind    "SHORT_INPUT": the input ends too early, with more bytes the decode can succeed (it is a BgnShortInput);
            "INVALID": the input is wrong, or ends too early inside a range of a known length;
            "VALUE": a value cannot be written; "UNSUPPORTED": the generated code cannot do it; "UNSPECIFIED": not known
    path    the field, as "Message.body", or the format or the function. "" if it is not known
    offset  of a decode: a position in the stream that it was given, not counted from where the decode began. Where the
            read that failed starts; for a check, where the stream is when it fails. None if it is not known (a stream
            without tell, or bytes that are not from the stream), and for an encode
    needed  of a SHORT_INPUT: with fewer bytes more than this the decode cannot get past the field. 0 if it is not known
    """
    def __init__(self, message="", kind="UNSPECIFIED", path="", offset=None, needed=0):
        super().__init__(message)
        self.kind = kind
        self.path = path
        self.offset = offset
        self.needed = needed

class BgnShortInput(BgnError, EOFError):
    """A SHORT_INPUT."""

class _BgnData(io.BytesIO):
    """Bytes that another stream has: bgn_source is that stream, which is now at their end, or (stream, position of
    the first of them), or None if it is not known."""
    bgn_source = None

class _BgnRange(_BgnData):
    """The bytes of a range whose end is known: more input does not make it longer."""

def _bgn_place(stream, position):
    """Where a position of stream is in the stream that the outermost decode was given, None if it is not known."""
    source = getattr(stream, "bgn_source", stream)
    if source is stream:
        return position
    if source is None:
        return None
    if isinstance(source, tuple):
        start = _bgn_place(*source)
    else:
        start = _bgn_place(source, source.tell() - stream.getbuffer().nbytes)
    return None if start is None else start + position

def _bgn_error(kind, path, what, stream=None, needed=0, back=0):
    # back: how many bytes the error is before the position of the stream
    offset = None
    if stream is not None:
        try:
            offset = _bgn_place(stream, stream.tell() - back)
        except Exception:  # no tell, or one that fails: there is no position
            pass
        if kind == "SHORT_INPUT" and isinstance(stream, _BgnRange):
            kind, needed = "INVALID", 0
    message = (path + ": " if path else "") + what + ("" if offset is None else f" (at offset {offset})")
    return (BgnShortInput if kind == "SHORT_INPUT" else BgnError)(message, kind, path, offset, needed)

def _bgn_short(stream, path, size, left, who=""):
    count = "1 byte" if size == 1 else f"{size} bytes"
    what = f"input ends: {who}{count}, {left} left" if who else f"input ends: {count} needed, {left} left"
    return _bgn_error("SHORT_INPUT", path, what, stream, size - left, left)

def _bgn_read_exact(stream, size, path, who=""):
    # read() of a stream returns what is left if that is less. A size from the input can be larger than the
    # memory, or than what read takes; one that is computed can be negative
    limit = 1 << 24
    if size < 0 or size >> 63:
        raise _bgn_error("INVALID", path, f"length out of range: {size}", stream)
    data = stream.read(min(size, limit))
    if size > limit:
        parts = [data]
        rest = size - builtins.len(data)
        while rest > 0 and parts[-1]:
            parts.append(stream.read(min(rest, limit)))
            rest -= builtins.len(parts[-1])
        data = b"".join(parts)
    if builtins.len(data) != size:
        raise _bgn_short(stream, path, size, builtins.len(data), who)
    return data
)PYTHON";
}  // namespace ebm2python
