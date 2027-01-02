// ADR 0074: the errors of generated C++ code (run by run.py, once as it is and once with
// BRGEN_ERROR_DETAIL). dns.hpp, websocket.hpp and bgp.hpp are in one program: the runtime of the
// errors (brgen::rt) is defined once.
#include "dns.hpp"
#include "websocket.hpp"
#include "bgp.hpp"
#include "input_from_bytes_offset.hpp"
#include "failing_function.hpp"
#include <cstdio>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
            failures++;                                                    \
        }                                                                  \
    } while (0)

using Kind = brgen::rt::ErrorKind;

static std::string text_of(const futils::error::Error<>& err) {
    return err.error<std::string>();
}

// the kind and the start of the text; with BRGEN_ERROR_DETAIL also the path, the offset and the
// bytes that are missing
static void expect(const char* name, const futils::error::Error<>& err, Kind kind, const char* path, const char* text, std::uint64_t needed = 0, std::int64_t offset = -1) {
    CHECK(bool(err), "%s: no error", name);
    auto got = text_of(err);
    CHECK(brgen::rt::error_kind(err) == kind, "%s: kind %s, want %s (%s)", name, brgen::rt::to_string(brgen::rt::error_kind(err)), brgen::rt::to_string(kind), got.c_str());
    CHECK(got.starts_with(text), "%s: text [%s], want it to start with [%s]", name, got.c_str(), text);
#ifdef BRGEN_ERROR_DETAIL
    auto d = err.as<brgen::rt::ErrorDetail>();
    CHECK(d != nullptr, "%s: no ErrorDetail (%s)", name, got.c_str());
    if (d) {
        CHECK(std::string(d->path) == path, "%s: path [%s], want [%s]", name, d->path, path);
        CHECK(d->kind == kind, "%s: detail kind %s", name, brgen::rt::to_string(d->kind));
        CHECK(d->needed == needed, "%s: needed %llu, want %llu", name, (unsigned long long)d->needed, (unsigned long long)needed);
        // dns and websocket keep no offset of the input: -1 (not known)
        CHECK(d->offset == offset, "%s: offset %lld, want %lld", name, (long long)d->offset, (long long)offset);
        auto want = std::string(text);
        if (offset >= 0) {
            want += " (at offset " + std::to_string(offset) + ")";
        }
        CHECK(got == want, "%s: text of the detail [%s], want [%s]", name, got.c_str(), want.c_str());
    }
#else
    // no detail: the text is that of futils (it adds the category and the sub_category)
    CHECK(err.type() == futils::error::ErrorType::c_str, "%s: not a literal", name);
#endif
}

template <class T>
static futils::error::Error<> decode(T& t, std::vector<std::uint8_t> data) {
    futils::binary::reader r{futils::view::rvec(data.data(), data.size())};
    return t.decode(r);
}

template <class T>
static futils::error::Error<> encode(const T& t, std::string& out) {
    futils::binary::writer w{futils::binary::resizable_buffer_writer<std::string>(), &out};
    return t.encode(w);
}

static void short_input() {
    PureLabel p;
    expect("short data", decode(p, {5, 'a'}), Kind::short_input, "PureLabel.data", "PureLabel.data: input ends", 4);
    DNSHeader h;
    expect("short bits", decode(h, {0, 0, 0}), Kind::short_input, "DNSHeader.recursion_available..return_code", "DNSHeader.recursion_available..return_code: input ends", 1);
    PureLabel q;
    expect("short length", decode(q, {}), Kind::short_input, "PureLabel.length", "PureLabel.length: input ends", 1);
}

static void check_decode() {
    PureLabel p;
    std::vector<std::uint8_t> data(71, 0);
    data[0] = 70;
    expect("check decode", decode(p, data), Kind::invalid, "PureLabel.length", "PureLabel.length: check failed: length <= 63");
}

static void check_encode() {
    PureLabel p;
    p.length = 70;
    p.data.resize(70);
    std::string out;
    expect("check encode", encode(p, out), Kind::value, "PureLabel.length", "PureLabel.length: check failed: length <= 63");
}

static void check_in_function() {
    DomainName name;
    for (int i = 0; i < 5; i++) {
        DNSLabel label;
        label.prefix = 0;
        label.label(std::vector<std::uint8_t>(63));
        name.labels.push_back(label);
    }
    DNSLabel end;
    end.prefix = 0;
    end.label(std::vector<std::uint8_t>());
    name.labels.push_back(end);
    std::string out;
    expect("check in a function", encode(name, out), Kind::value, "DomainName.encode", "DomainName.encode: check failed: total <= 255");
}

static void user_error() {
    DNSLabel l;
    expect("error() of decode", decode(l, {0x40}), Kind::invalid, "DNSLabel.decode", "DNSLabel.decode: unexpected label");
}

static void union_case() {
    DNSLabel l;
    l.prefix = 3;
    std::string out;
    expect("union", encode(l, out), Kind::value, "DNSLabel", "DNSLabel: the union holds another case than its condition chooses");
}

static void bit_width() {
    DNSLabel l;
    l.prefix = 5;
    std::string out;
    expect("bits", encode(l, out), Kind::value, "DNSLabel.prefix", "DNSLabel.prefix: does not fit in 2 bits");
}

static void output_full() {
    PureLabel p;
    p.length = 1;
    p.data = {'a'};
    std::uint8_t buf[1];
    futils::binary::writer w{futils::view::wvec(buf, 1)};
    expect("output full", p.encode(w), Kind::short_output, "PureLabel.data", "PureLabel.data: output full", 1);
}

static void other_file() {
    Frame f;
    expect("other file", decode(f, {0x09, 0x00}), Kind::invalid, "Frame.FIN", "Frame.FIN: check failed: FIN == 1");
}

static void invalid_if_short() {
    PureLabel p;
    auto err = decode(p, {5, 'a'});
    auto text = text_of(err);
    auto changed = brgen::rt::invalid_if_short(futils::error::Error<>(err));
    CHECK(brgen::rt::error_kind(changed) == Kind::invalid, "invalid_if_short: %s", text_of(changed).c_str());
    CHECK(brgen::rt::error_kind(err) == Kind::short_input && text_of(err) == text, "the error it was made from does not change");
    // a short input that ends with the whole input stays one, through a range of a known length too
    auto kept = brgen::rt::keep_short(futils::error::Error<>(err));
    CHECK(brgen::rt::error_kind(kept) == Kind::short_input, "keep_short: %s", text_of(kept).c_str());
    CHECK(brgen::rt::error_kind(brgen::rt::invalid_if_short(std::move(kept))) == Kind::short_input, "a kept short input is not made invalid");
    // the other kinds do not change
    std::string out;
    PureLabel v;
    v.length = 70;
    v.data.resize(70);
    CHECK(brgen::rt::error_kind(brgen::rt::invalid_if_short(encode(v, out))) == Kind::value, "a value error stays one");
}

static void range_of_known_length() {
    // bgp.bgn: four_octet_as :u32(input=input.subrange(len)). The offset is counted from the start
    // of the input of the decode.
    Capability c;
    // len 3: the u32 does not fit in the range of 3 bytes, which the input has: invalid data
    expect("short in a range", decode(c, {65, 3, 0, 0, 0}), Kind::invalid, "Capability.four_octet_as", "Capability.four_octet_as: input ends", 0, 2);
    // len 4, but 2 bytes in the input: more input may make it decode
    Capability d;
    expect("range out of the input", decode(d, {65, 4, 0, 0}), Kind::short_input, "Capability.four_octet_as", "Capability.four_octet_as: input ends", 2, 2);
    Capability e;
    CHECK(!decode(e, {65, 4, 0, 0, 0xfd, 0xe8}) && e.four_octet_as() && *e.four_octet_as() == 65000, "a capability decodes");
}

static void input_from_data() {
    // input_from_bytes_offset.bgn: x :LongInner(input = data) after n :u8 and data :[n]u8. LongInner is
    // head :[20]u8 and tail :u8, so with n = 20 its tail is not in data: invalid, at offset 1 + 20 of
    // the input (20 in data)
    std::vector<std::uint8_t> in(1 + 20 + 1, 0);
    in[0] = 20;
    OffsetLongBytes v;
    expect("in data", decode(v, in), Kind::invalid, "LongInner.tail", "LongInner.tail: input ends", 0, 21);
    // n = 30 and 10 bytes: data itself is short, at offset 1
    std::vector<std::uint8_t> cut(1 + 10, 0);
    cut[0] = 30;
    OffsetLongBytes w;
    expect("data short", decode(w, cut), Kind::short_input, "OffsetLongBytes.data", "OffsetLongBytes.data: input ends", 20, 1);
}

static void failing_function() {
    // failing_function.bgn: the error of a function goes through the functions and the formats that call it
    FailMethod m;
    expect("method", decode(m, {10, 20}), Kind::invalid, "FailMethod.a", "FailMethod.a: check failed: a < 10", 0, -1);
    FailVoid v;
    expect("error() in a function", decode(v, {10, 1}), Kind::invalid, "small", "small: not small", 0, -1);
    FailNested n;
    expect("two functions deep", decode(n, {3, 1}), Kind::invalid, "", "check failed: n % 2 == 0", 0, -1);
    v.a = 10;
    std::string out;
    CHECK(brgen::rt::error_kind(encode(v, out)) == Kind::invalid, "the same error from an encode");
    FailMethod ok;
    std::uint8_t result = 0;
    CHECK(!decode(ok, {9, 18}) && !ok.get(result) && result == 18, "a function that does not fail gives its result");
}

static void no_false_kind() {
    // errors that are not made by the generated code have no kind
    CHECK(brgen::rt::error_kind(futils::error::Error<>("x", futils::error::Category::lib)) == Kind::unspecified, "lib 0");
    CHECK(brgen::rt::error_kind(futils::error::Error<>("x", futils::error::Category::lib, 0x101)) == Kind::unspecified, "lib 0x101 (fnet)");
    CHECK(brgen::rt::error_kind(futils::error::Error<>("x", futils::error::Category::app, 1)) == Kind::unspecified, "app 1");
    CHECK(brgen::rt::error_kind(futils::error::Error<>("x", futils::error::Category::os, 2)) == Kind::unspecified, "os 2");
    CHECK(brgen::rt::error_kind(futils::error::Error<>()) == Kind::unspecified, "no error");
    // and the helpers leave them as they are
    auto other = brgen::rt::invalid_if_short(futils::error::Error<>("y", futils::error::Category::app, 1));
    CHECK(other.category() == futils::error::Category::app && other.sub_category() == 1, "an app error is left as it is");
}

static void success() {
    PureLabel p;
    CHECK(!decode(p, {2, 'a', 'b'}), "a label decodes");
    std::string out;
    CHECK(!encode(p, out) && out == std::string("\x02" "ab"), "and encodes again");
}

int main() {
    short_input();
    check_decode();
    check_encode();
    check_in_function();
    user_error();
    union_case();
    bit_width();
    output_full();
    other_file();
    invalid_if_short();
    range_of_known_length();
    input_from_data();
    failing_function();
    no_false_kind();
    success();
#ifdef BRGEN_ERROR_DETAIL
    const char* mode = "BRGEN_ERROR_DETAIL";
#else
    const char* mode = "default";
#endif
    std::printf("%s: %s\n", mode, failures ? "FAIL" : "OK");
    return failures ? 1 : 0;
}
