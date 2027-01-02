/*license*/
#pragma once
#include <string_view>

namespace ebm2ruby {
    // At the start of every generated file, after the requires
    constexpr std::string_view ruby_runtime = R"RUBY(# A failure of a decode or an encode: `rescue BgnError` gets all of them. A program tells failures apart by
# kind; the text can change.
#
# kind    "SHORT_INPUT": the input ends too early, with more bytes the decode can succeed (a BgnShortInput);
#         "INVALID": the input is wrong, or ends too early inside a range of a known length;
#         "VALUE": a value cannot be written; "UNSUPPORTED": the generated code cannot do it; "UNSPECIFIED": not known
# path    the field, as "Message.body", or the format or the function. "" if it is not known
# offset  of a decode: a position in the stream that it was given, not counted from where the decode began. Where
#         the read that failed starts; for a check, where the stream is when it fails. nil if it is not known
#         (a stream without pos, or bytes that are not from the stream), and for an encode
# needed  of a "SHORT_INPUT": with fewer bytes more than this the decode cannot get past the field. 0 if not known
module BgnError
    attr_reader :kind, :path, :offset, :needed
    def initialize(message = nil, kind = "UNSPECIFIED", path = "", offset = nil, needed = 0)
        super(message)
        @kind = kind
        @path = path
        @offset = offset
        @needed = needed
    end
end

class BgnFailure < RuntimeError
    include BgnError
end

class BgnShortInput < EOFError
    include BgnError
end

# Bytes that another stream has: bgn_source is that stream, which is now at their end, or [stream, position of
# the first of them], or nil if it is not known.
class BgnData < StringIO
    attr_accessor :bgn_source
end

# The bytes of a range whose end is known: more input does not make it longer.
class BgnRange < BgnData
end

# Where a position of stream is in the stream that the outermost decode was given, nil if it is not known.
def _bgn_place(stream, position)
    return position unless stream.respond_to?(:bgn_source)
    source = stream.bgn_source
    return nil if source.nil?
    start = source.is_a?(Array) ? _bgn_place(*source) : _bgn_place(source, source.pos - stream.size)
    return start && start + position
end

# back: how many bytes the error is before the position of the stream
def _bgn_error(kind, path, what, stream = nil, needed = 0, back = 0)
    offset = nil
    unless stream.nil?
        begin
            offset = _bgn_place(stream, stream.pos - back)
        rescue StandardError # no pos, or one that fails: there is no position
        end
        kind, needed = "INVALID", 0 if kind == "SHORT_INPUT" && stream.is_a?(BgnRange)
    end
    message = (path.empty? ? "" : path + ": ") + what + (offset.nil? ? "" : " (at offset #{offset})")
    return (kind == "SHORT_INPUT" ? BgnShortInput : BgnFailure).new(message, kind, path, offset, needed)
end

def _bgn_short(stream, path, size, left, who = "")
    count = size == 1 ? "1 byte" : "#{size} bytes"
    what = who.empty? ? "input ends: #{count} needed, #{left} left" : "input ends: #{who}#{count}, #{left} left"
    return _bgn_error("SHORT_INPUT", path, what, stream, size - left, left)
end

def _bgn_read_exact(stream, size, path, who = "")
    # read() of a stream returns what is left if that is less. A size from the input can be larger than the
    # memory, or than what read takes; one that is computed can be negative
    limit = 1 << 24
    raise _bgn_error("INVALID", path, "length out of range: #{size}", stream) if size < 0 || size >> 63 != 0
    data = stream.read([size, limit].min) || +""
    while data.bytesize < size
        part = stream.read([size - data.bytesize, limit].min)
        break if part.nil?
        data << part
    end
    raise _bgn_short(stream, path, size, data.bytesize, who) if data.bytesize != size
    return data
end
)RUBY";
}  // namespace ebm2ruby
