// The bytes of BGP messages, through the code that ebm2cpp generated from example/bgp.bgn (gen/bgp.hpp).
// The generated code reads and writes the fields. What it does not know is here:
// the choice of a NOTIFICATION or of an RFC 7606 action, and every length field on encode.
#include "wire.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

// the path of a failure (brgen::rt::ErrorDetail, ADR 0074). wire.cpp is the one file that includes the
// generated code, so the whole program has the same definition of it.
#define BRGEN_ERROR_DETAIL
#include "bgp.hpp"

namespace bgp {
namespace {

using ::futils::binary::reader;
using ::futils::binary::writer;

std::string text(const ::futils::error::Error<>& e) {
    return e.template error<std::string>();
}

reader reader_of(const std::uint8_t* p, std::size_t n) {
    return reader{::futils::view::rvec(p, n)};
}

// an encode of ours that the generated code refuses is a bug of this program
[[noreturn]] void encode_bug(const char* what, const ::futils::error::Error<>& e) {
    std::fprintf(stderr, "bgp-speaker: encode of %s failed: %s\n", what, text(e).c_str());
    std::abort();
}

template <class F>
Bytes encode_with(const char* what, F&& f) {
    std::string buf;
    writer w{::futils::binary::resizable_buffer_writer<std::string>(), &buf};
    if (auto e = f(w)) {
        encode_bug(what, e);
    }
    return Bytes(buf.begin(), buf.end());
}

std::size_t prefix_bytes(std::uint8_t bits) {
    return (bits + 7) / 8;
}

Error reset(std::uint8_t code, std::uint8_t subcode, std::string t, Bytes data = {}) {
    return Error{Action::session_reset, code, subcode, std::move(data), std::move(t)};
}

// RFC 4271 4.1: the header, with the generated BGPHeader
std::optional<Error> check_header(const std::uint8_t* p, std::size_t& length) {
    BGPHeader h;
    auto r = reader_of(p, header_size);
    if (auto e = h.decode(r)) {
        // 19 bytes are there, so the one check that can fail is the marker (the error is only a text)
        return reset(1, 1, "header: " + text(e));
    }
    length = h.length;
    Bytes len_field{p[16], p[17]};
    if (h.length < header_size || h.length > max_message_size) {
        return reset(1, 2, "header: length " + std::to_string(h.length), len_field);
    }
    auto t = static_cast<std::uint8_t>(h.type);
    std::size_t min = 0, max = max_message_size;
    switch (t) {
        case 1: min = 29; break;                  // OPEN (4.2)
        case 2: min = 23; break;                  // UPDATE (4.3)
        case 3: min = 21; break;                  // NOTIFICATION (4.5)
        case 4: min = max = 19; break;            // KEEPALIVE (4.4)
        case 5: min = max = 23; break;            // ROUTE-REFRESH (RFC 2918 3)
        default: return reset(1, 3, "header: type " + std::to_string(t), Bytes{t});
    }
    if (h.length < min || h.length > max) {
        return reset(1, 2, "header: length " + std::to_string(h.length) + " for type " + std::to_string(t), len_field);
    }
    return std::nullopt;
}

Prefix prefix_of(Afi afi, std::uint8_t bits, const std::vector<std::uint8_t>& bytes) {
    Prefix p;
    p.afi = afi;
    p.len = bits;
    std::copy_n(bytes.begin(), std::min<std::size_t>(bytes.size(), 16), p.addr.begin());
    // the bits after the length do not matter (RFC 4271 4.3): clear them, so that equal prefixes compare equal
    for (std::size_t i = 0; i < 16; i++) {
        int keep = int(bits) - int(i) * 8;
        if (keep <= 0) {
            p.addr[i] = 0;
        }
        else if (keep < 8) {
            p.addr[i] &= std::uint8_t(0xff << (8 - keep));
        }
    }
    return p;
}

std::vector<std::uint8_t> bytes_of(const Prefix& p) {
    return std::vector<std::uint8_t>(p.addr.begin(), p.addr.begin() + prefix_bytes(p.len));
}

// --- OPEN ---

Decoded decode_open(const std::uint8_t* p, std::size_t n, BGPSessionState& st) {
    BGPPacket pkt;
    BGPSessionStateRuntimeState rs{};
    auto r = reader_of(p, n);
    if (auto e = pkt.decode_impl(r, st, rs)) {
        // the check of the hold time (RFC 4271 6.2) is told from the other failures by its path
        if (auto d = e.as<::brgen::rt::ErrorDetail>(); d && d->kind == ::brgen::rt::ErrorKind::invalid && std::string_view(d->path) == "Open.hold") {
            return {std::nullopt, reset(2, 6, "OPEN: " + text(e))};
        }
        return {std::nullopt, reset(2, 0, "OPEN: " + text(e))};
    }
    const ::Open* o = pkt.open();
    Message m;
    m.type = Type::open;
    m.open.version = o->version;
    m.open.my_as = o->as;
    m.open.hold = o->hold;
    m.open.id = o->id;
    for (const BGPOption& opt : o->options) {
        const auto* caps = opt.capability();
        if (!caps) {
            m.open.unsupported_params.push_back(static_cast<std::uint8_t>(opt.type));
            continue;
        }
        for (const Capability& c : *caps) {
            if (const auto* mp = c.multi_protocol()) {
                m.open.caps.any_multiprotocol = true;
                if (mp->safi == SAFI::Unicast && mp->afi == AFI::IPv4) m.open.caps.ipv4_unicast = true;
                if (mp->safi == SAFI::Unicast && mp->afi == AFI::IPv6) m.open.caps.ipv6_unicast = true;
            }
            else if (const auto* as4 = c.four_octet_as()) {
                m.open.caps.four_octet_as = *as4;
            }
            else if (c.code == CapabilityCode::route_refresh) {
                m.open.caps.route_refresh = true;
            }
            // other capabilities: ignored (RFC 5492 3)
        }
    }
    if (!m.open.caps.any_multiprotocol) {
        m.open.caps.ipv4_unicast = true;  // RFC 4760 8
    }
    if (m.open.version != 4) {
        return {std::nullopt, reset(2, 1, "OPEN: version " + std::to_string(m.open.version), Bytes{0, 4})};
    }
    if (m.open.id == 0) {
        return {std::nullopt, reset(2, 3, "OPEN: BGP identifier 0")};
    }
    return {std::move(m), std::nullopt};
}

// --- UPDATE, piece by piece, so that an error has a place and an RFC 7606 action ---

enum Code : std::uint8_t {
    ORIGIN = 1, AS_PATH = 2, NEXT_HOP = 3, MED = 4, LOCAL_PREF = 5, ATOMIC_AGGREGATE = 6, AGGREGATOR = 7,
    COMMUNITIES = 8, MP_REACH = 14, MP_UNREACH = 15, EXT_COMMUNITIES = 16, AS4_PATH = 17, AS4_AGGREGATOR = 18,
};

bool known(std::uint8_t c) {
    switch (c) {
        case ORIGIN: case AS_PATH: case NEXT_HOP: case MED: case LOCAL_PREF: case ATOMIC_AGGREGATE:
        case AGGREGATOR: case COMMUNITIES: case MP_REACH: case MP_UNREACH: case AS4_PATH: case AS4_AGGREGATOR:
            return true;
    }
    return false;
}

bool well_known(std::uint8_t c) {
    return c == ORIGIN || c == AS_PATH || c == NEXT_HOP || c == LOCAL_PREF || c == ATOMIC_AGGREGATE;
}

// the flags (optional, transitive) of a known attribute (RFC 4271 5, RFC 4760 3 and 4, RFC 6793 3)
std::pair<int, int> expected_flags(std::uint8_t c) {
    if (well_known(c)) return {0, 1};
    if (c == MED || c == MP_REACH || c == MP_UNREACH) return {1, 0};
    return {1, 1};  // AGGREGATOR, COMMUNITIES, AS4_PATH, AS4_AGGREGATOR
}

// what to do when a known attribute is malformed (RFC 7606 7)
Action action_for(std::uint8_t c) {
    switch (c) {
        case ATOMIC_AGGREGATE: case AGGREGATOR: case AS4_PATH: case AS4_AGGREGATOR:
            return Action::attribute_discard;
        case MP_REACH: case MP_UNREACH:
            return Action::session_reset;  // the NLRI is in it (RFC 7606 3 (j), 5.3)
        default:
            return Action::treat_as_withdraw;
    }
}

struct UpdateDecoder {
    const std::uint8_t* body;
    std::size_t size;
    const Session& s;
    BGPSessionState st;
    Message m;
    std::optional<Error> fatal;
    std::map<std::uint8_t, bool> seen;
    std::optional<std::vector<Segment>> as4_path;
    std::optional<std::pair<std::uint32_t, std::array<std::uint8_t, 4>>> as4_aggregator;
    bool has_origin = false, has_as_path = false, has_next_hop = false;

    void soft(Action a, std::string t) {
        m.errors.push_back(Error{a, 3, 0, {}, std::move(t)});
    }

    void attr_error(std::uint8_t code, std::string t, const std::uint8_t* attr, std::size_t attr_len) {
        Action a = action_for(code);
        if (a == Action::session_reset) {
            fatal = reset(3, 9, std::move(t), Bytes(attr, attr + attr_len));  // Optional Attribute Error
        }
        else {
            soft(a, std::move(t));
        }
    }

    bool nlri_list(Afi afi, const std::vector<NetWorkReachabilityInfo>& in, std::vector<Prefix>& out, const char* where) {
        std::uint8_t max = afi == Afi::ipv4 ? 32 : 128;
        for (const auto& x : in) {
            if (x.prefix_len > max) {
                fatal = reset(3, 10, std::string(where) + ": prefix length " + std::to_string(x.prefix_len));
                return false;
            }
            out.push_back(prefix_of(afi, x.prefix_len, x.prefix));
        }
        return true;
    }

    void run() {
        // withdrawn routes (the generated WithdrawnRoutes)
        WithdrawnRoutes wr;
        BGPSessionStateRuntimeState rs{};
        auto r = reader_of(body, size);
        if (auto e = wr.decode_impl(r, rs)) {
            // the length or a prefix? The range of the length goes out of the message: more bytes are
            // needed. A prefix that does not fit in it is invalid data (ADR 0074).
            if (::brgen::rt::error_kind(e) == ::brgen::rt::ErrorKind::short_input) {
                fatal = reset(3, 1, "withdrawn routes: " + text(e));
            }
            else {
                fatal = reset(3, 10, "withdrawn routes: " + text(e));
            }
            return;
        }
        for (const auto& w : wr.data) {
            m.update.withdrawn.push_back(prefix_of(Afi::ipv4, w.bits, w.prefix));
        }
        std::size_t pos = r.offset();
        if (pos + 2 > size) {
            fatal = reset(3, 1, "total path attribute length: not there");
            return;
        }
        std::size_t total = std::size_t(body[pos] << 8 | body[pos + 1]);
        pos += 2;
        if (pos + total > size) {
            fatal = reset(3, 1, "total path attribute length " + std::to_string(total) + " is past the message");
            return;
        }
        attributes(body + pos, total);
        if (fatal) return;
        // NLRI (the generated NetWorkReachabilityInfo, one after another)
        std::vector<NetWorkReachabilityInfo> nlri;
        auto nr = reader_of(body + pos + total, size - pos - total);
        while (!nr.remain().empty()) {
            NetWorkReachabilityInfo x;
            if (auto e = x.decode(nr)) {
                fatal = reset(3, 10, "NLRI: " + text(e));
                return;
            }
            nlri.push_back(std::move(x));
        }
        if (!nlri_list(Afi::ipv4, nlri, m.update.nlri, "NLRI")) return;
        if (!nlri.empty() && total == 0) {
            fatal = reset(3, 1, "NLRI without path attributes");
            return;
        }
        merge_as4();
        // RFC 7606 3 (d): a missing well-known mandatory attribute, when there is something to announce
        bool v4 = !nlri.empty();
        if (!m.update.nlri.empty()) {
            std::string missing;
            if (!has_origin) missing += " ORIGIN";
            if (!has_as_path) missing += " AS_PATH";
            if (v4 && !has_next_hop) missing += " NEXT_HOP";
            if (!missing.empty()) soft(Action::treat_as_withdraw, "missing well-known attribute:" + missing);
        }
    }

    void attributes(const std::uint8_t* p, std::size_t total) {
        std::size_t pos = 0;
        while (pos < total) {
            std::size_t left = total - pos;
            // the flags and the type (the generated AttributeType), then the length
            AttributeType at;
            auto tr = reader_of(p + pos, std::min<std::size_t>(left, 2));
            if (left < 3 || at.decode(tr) || (at.extended && left < 4)) {
                soft(Action::treat_as_withdraw, "path attributes: " + std::to_string(left) + " octets left, not an attribute (RFC 7606 4)");
                return;
            }
            std::size_t hl = at.extended ? 4 : 3;
            std::size_t len = at.extended ? std::size_t(p[pos + 2] << 8 | p[pos + 3]) : p[pos + 2];
            std::uint8_t code = static_cast<std::uint8_t>(at.code);
            if (hl + len > left) {
                // the attribute runs past the attributes; the ones after it cannot be found (RFC 7606 4)
                if (code == MP_REACH || code == MP_UNREACH) {
                    fatal = reset(3, 9, "attribute " + std::to_string(code) + ": length " + std::to_string(len) + " is past the attributes");
                }
                else {
                    soft(Action::treat_as_withdraw, "attribute " + std::to_string(code) + ": length " + std::to_string(len) + " is past the attributes");
                }
                return;
            }
            one(at, code, p + pos, hl + len, p + pos + hl, len);
            if (fatal) return;
            pos += hl + len;
        }
    }

    void one(const AttributeType& at, std::uint8_t code, const std::uint8_t* attr, std::size_t attr_len, const std::uint8_t* value, std::size_t len) {
        std::string name = "attribute " + std::to_string(code);
        if (!known(code)) {
            if (!at.option) {
                fatal = reset(3, 2, name + ": unrecognized well-known attribute", Bytes(attr, attr + attr_len));
            }
            else if (at.transitive) {
                std::uint8_t flags = std::uint8_t(attr[0] & 0xf0) | 0x20;  // partial (RFC 4271 9)
                m.update.attrs.unknown.push_back(RawAttribute{std::uint8_t(flags & ~0x10), code, Bytes(value, value + len)});
            }
            return;  // an unrecognized optional non-transitive attribute is ignored
        }
        if (seen[code]) {
            if (code == MP_REACH || code == MP_UNREACH) {
                fatal = reset(3, 1, name + ": twice");  // RFC 7606 3 (g)
            }
            return;  // all but the first are discarded (RFC 7606 3 (g))
        }
        seen[code] = true;
        auto [opt, trans] = expected_flags(code);
        if (at.option != opt || at.transitive != trans) {
            attr_error(code, name + ": flags optional=" + std::to_string(at.option) + " transitive=" + std::to_string(at.transitive) + " (RFC 7606 3 (c))", attr, attr_len);
            return;
        }
        PathAttribute pa;
        BGPSessionStateRuntimeState rs{};
        auto r = reader_of(attr, attr_len);
        if (auto e = pa.decode_impl(r, st, rs)) {
            attr_error(code, name + ": " + text(e), attr, attr_len);
            return;
        }
        auto& a = m.update.attrs;
        switch (code) {
            case ORIGIN:
                if (static_cast<std::uint8_t>(*pa.origin()) > 2) {
                    attr_error(code, name + ": ORIGIN " + std::to_string(int(*pa.origin())) + " is not defined", attr, attr_len);
                    return;
                }
                a.origin = static_cast<Origin>(*pa.origin());
                has_origin = true;
                break;
            case AS_PATH:
                a.as_path.clear();
                for (const AsPathSegment& sg : pa.as_path()->segments) {
                    auto t = static_cast<std::uint8_t>(sg.type);
                    if (t != 1 && t != 2) {
                        attr_error(code, name + ": segment type " + std::to_string(t), attr, attr_len);  // RFC 7606 7.2
                        return;
                    }
                    Segment seg{static_cast<SegmentType>(t), {}};
                    if (const auto* d4 = sg.data4(st)) seg.as.assign(d4->begin(), d4->end());
                    else if (const auto* d2 = sg.data(st)) seg.as.assign(d2->begin(), d2->end());
                    if (seg.as.empty()) {
                        attr_error(code, name + ": an empty segment", attr, attr_len);  // RFC 7606 7.2
                        return;
                    }
                    a.as_path.push_back(std::move(seg));
                }
                has_as_path = true;
                break;
            case NEXT_HOP:
                a.next_hop = *pa.next_hop();
                has_next_hop = true;
                break;
            case MED: a.med = *pa.multi_exit_disc(); break;
            case LOCAL_PREF:
                if (s.ebgp) return;  // from an external peer it is ignored (RFC 7606 7.5)
                a.local_pref = *pa.local_pref();
                break;
            case ATOMIC_AGGREGATE: a.atomic_aggregate = true; break;
            case AGGREGATOR: {
                const Aggregator* ag = pa.aggregator();
                if (ag->addr.size() != 4) {
                    attr_error(code, name + ": length " + std::to_string(len), attr, attr_len);  // RFC 7606 7.7
                    return;
                }
                std::array<std::uint8_t, 4> addr;
                std::copy_n(ag->addr.begin(), 4, addr.begin());
                std::uint32_t as = ag->as4(st) ? *ag->as4(st) : *ag->as(st);
                a.aggregator = std::make_pair(as, addr);
                break;
            }
            case COMMUNITIES: {
                if (len % 4 != 0) {
                    attr_error(code, name + ": length " + std::to_string(len), attr, attr_len);  // RFC 7606 7.8
                    return;
                }
                a.communities = *pa.communities();
                break;
            }
            case MP_REACH: {
                const MPReachNLRI* mp = pa.mp_reach_nlri();
                const auto* list = mp->nlri();
                if (!list || mp->sub_seq_addr_family_id != SAFI::Unicast) return;  // not a family of this speaker
                Afi afi = mp->address_family == AFI::IPv6 ? Afi::ipv6 : Afi::ipv4;
                if (afi == Afi::ipv6) {
                    if (mp->next_hop_len != 16 && mp->next_hop_len != 32) {
                        fatal = reset(3, 9, name + ": next hop length " + std::to_string(mp->next_hop_len));
                        return;
                    }
                    std::copy_n(mp->next_hop.begin(), 16, a.next_hop6.begin());
                }
                else {
                    if (mp->next_hop_len != 4) {
                        fatal = reset(3, 9, name + ": next hop length " + std::to_string(mp->next_hop_len));
                        return;
                    }
                    std::copy_n(mp->next_hop.begin(), 4, a.next_hop.begin());
                    has_next_hop = true;
                }
                nlri_list(afi, *list, m.update.nlri, "MP_REACH_NLRI");
                break;
            }
            case MP_UNREACH: {
                const MPUnreachNLRI* mp = pa.mp_unreach_nlri();
                const auto* list = mp->nlri();
                if (!list || mp->sub_seq_addr_family_id != SAFI::Unicast) return;
                nlri_list(mp->address_family == AFI::IPv6 ? Afi::ipv6 : Afi::ipv4, *list, m.update.withdrawn, "MP_UNREACH_NLRI");
                break;
            }
            case AS4_PATH: {
                std::vector<Segment> path;
                for (const As4PathSegment& sg : pa.as4_path()->segments) {
                    auto t = static_cast<std::uint8_t>(sg.type);
                    if ((t != 1 && t != 2) || sg.data.empty()) {
                        attr_error(code, name + ": segment type " + std::to_string(t), attr, attr_len);
                        return;
                    }
                    path.push_back(Segment{static_cast<SegmentType>(t), std::vector<std::uint32_t>(sg.data.begin(), sg.data.end())});
                }
                as4_path = std::move(path);
                break;
            }
            case AS4_AGGREGATOR: {
                const As4Aggregator* ag = pa.as4_aggregator();
                as4_aggregator = std::make_pair(ag->as, ag->addr);
                break;
            }
        }
    }

    // RFC 6793 4.2.3: from a speaker without 4-octet AS numbers, AS4_PATH and AS4_AGGREGATOR complete the 2-octet ones.
    // Between two speakers with them, the AS4 attributes are discarded (4.1).
    void merge_as4() {
        if (s.four_octet_as) return;
        auto& a = m.update.attrs;
        if (as4_aggregator) {
            if (a.aggregator && a.aggregator->first != as_trans) return;  // both ignored
            if (a.aggregator) a.aggregator = as4_aggregator;
        }
        if (!as4_path) return;
        std::size_t n2 = a.path_length(), n4 = 0;
        for (auto& sg : *as4_path) n4 += sg.type == SegmentType::as_set ? 1 : sg.as.size();
        if (n2 < n4) return;  // AS4_PATH is ignored
        std::vector<Segment> merged;
        std::size_t keep = n2 - n4;
        for (auto& sg : a.as_path) {
            if (keep == 0) break;
            if (sg.type == SegmentType::as_set) {
                merged.push_back(sg);
                keep--;
                continue;
            }
            Segment part{sg.type, {}};
            for (auto as : sg.as) {
                if (keep == 0) break;
                part.as.push_back(as);
                keep--;
            }
            merged.push_back(std::move(part));
        }
        for (auto& sg : *as4_path) merged.push_back(sg);
        a.as_path = std::move(merged);
    }
};

// --- encode ---

std::size_t as_path_size(const std::vector<Segment>& path, std::size_t width) {
    std::size_t n = 0;
    for (auto& sg : path) n += 2 + sg.as.size() * width;
    return n;
}

void set_len(PathAttribute& pa, std::size_t len) {
    pa.type.extended = len > 255;
    if (!pa.len(std::uint16_t(len))) {
        std::fprintf(stderr, "bgp-speaker: attribute length %zu\n", len);
        std::abort();
    }
}

PathAttribute attr(std::uint8_t code, std::size_t len) {
    PathAttribute pa;
    auto [opt, trans] = expected_flags(code);
    pa.type.option = std::uint8_t(opt);
    pa.type.transitive = std::uint8_t(trans);
    pa.type.code = static_cast<AttributeCode>(code);
    set_len(pa, len);
    return pa;
}

void must(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "bgp-speaker: the setter of %s refused the value\n", what);
        std::abort();
    }
}

// the attributes, without MP_REACH_NLRI / MP_UNREACH_NLRI
std::vector<PathAttribute> attributes_of(const Attributes& a, const Session& s, bool with_next_hop, BGPSessionState& st) {
    std::vector<PathAttribute> out;
    {
        auto pa = attr(ORIGIN, 1);
        must(pa.origin(static_cast<::Origin>(a.origin)), "ORIGIN");
        out.push_back(std::move(pa));
    }
    bool large = false;
    for (auto& sg : a.as_path)
        for (auto as : sg.as) large |= as > 0xffff;
    {
        std::size_t width = s.four_octet_as ? 4 : 2;
        auto pa = attr(AS_PATH, as_path_size(a.as_path, width));
        AsPath path;
        for (auto& sg : a.as_path) {
            AsPathSegment seg;
            seg.type = static_cast<AsPathSegmentType>(sg.type);
            seg.len = std::uint8_t(sg.as.size());
            if (s.four_octet_as) {
                must(seg.data4(std::vector<std::uint32_t>(sg.as.begin(), sg.as.end()), st), "AS_PATH data4");
            }
            else {
                std::vector<std::uint16_t> v;
                for (auto as : sg.as) v.push_back(as > 0xffff ? as_trans : std::uint16_t(as));  // RFC 6793 4.2.2
                must(seg.data(std::move(v), st), "AS_PATH data");
            }
            path.segments.push_back(std::move(seg));
        }
        must(pa.as_path(std::move(path)), "AS_PATH");
        out.push_back(std::move(pa));
    }
    if (with_next_hop) {
        auto pa = attr(NEXT_HOP, 4);
        must(pa.next_hop(a.next_hop), "NEXT_HOP");
        out.push_back(std::move(pa));
    }
    if (a.med) {
        auto pa = attr(MED, 4);
        must(pa.multi_exit_disc(*a.med), "MED");
        out.push_back(std::move(pa));
    }
    if (a.local_pref && !s.ebgp) {
        auto pa = attr(LOCAL_PREF, 4);
        must(pa.local_pref(*a.local_pref), "LOCAL_PREF");
        out.push_back(std::move(pa));
    }
    if (a.atomic_aggregate) {
        out.push_back(attr(ATOMIC_AGGREGATE, 0));
    }
    if (a.aggregator) {
        bool wide = s.four_octet_as;
        auto pa = attr(AGGREGATOR, wide ? 8 : 6);
        Aggregator ag;
        if (wide) must(ag.as4(a.aggregator->first, st), "AGGREGATOR as4");
        else must(ag.as(a.aggregator->first > 0xffff ? as_trans : std::uint16_t(a.aggregator->first), st), "AGGREGATOR as");
        ag.addr.assign(a.aggregator->second.begin(), a.aggregator->second.end());
        must(pa.aggregator(std::move(ag)), "AGGREGATOR");
        out.push_back(std::move(pa));
    }
    if (!a.communities.empty()) {
        auto pa = attr(COMMUNITIES, a.communities.size() * 4);
        must(pa.communities(a.communities), "COMMUNITIES");
        out.push_back(std::move(pa));
    }
    if (!s.four_octet_as && large) {
        // RFC 6793 4.2.2: the real path, for a speaker that has only 2-octet ASes
        auto pa = attr(AS4_PATH, as_path_size(a.as_path, 4));
        As4Path path;
        for (auto& sg : a.as_path) {
            As4PathSegment seg;
            seg.type = static_cast<AsPathSegmentType>(sg.type);
            seg.len = std::uint8_t(sg.as.size());
            seg.data.assign(sg.as.begin(), sg.as.end());
            path.segments.push_back(std::move(seg));
        }
        must(pa.as4_path(std::move(path)), "AS4_PATH");
        out.push_back(std::move(pa));
        if (a.aggregator && a.aggregator->first > 0xffff) {
            auto pb = attr(AS4_AGGREGATOR, 8);
            As4Aggregator ag;
            ag.as = a.aggregator->first;
            ag.addr = a.aggregator->second;
            must(pb.as4_aggregator(ag), "AS4_AGGREGATOR");
            out.push_back(std::move(pb));
        }
    }
    for (auto& u : a.unknown) {
        PathAttribute pa;
        pa.type.option = 1;
        pa.type.transitive = 1;
        pa.type.partial = 1;
        pa.type.code = static_cast<AttributeCode>(u.code);
        set_len(pa, u.value.size());
        must(pa.data(u.value), "an unknown attribute");
        out.push_back(std::move(pa));
    }
    return out;
}

std::size_t attr_size(const PathAttribute& pa) {
    return (pa.type.extended ? 4 : 3) + *pa.len();
}

Bytes encode_packet(BGPPacket& pkt, std::size_t length, const Session& s) {
    pkt.header.marker.fill(0xff);
    pkt.header.length = std::uint16_t(length);
    BGPSessionState st{s.four_octet_as};
    Bytes b = encode_with("a message", [&](writer& w) { return pkt.encode_impl(w, st); });
    if (b.size() != length) {
        std::fprintf(stderr, "bgp-speaker: a message of %zu bytes, %zu expected\n", b.size(), length);
        std::abort();
    }
    return b;
}

Bytes encode_update(const std::vector<Prefix>& withdrawn4, std::vector<PathAttribute> attrs,
                    const std::vector<Prefix>& nlri4, const Session& s) {
    ::Update u;
    std::size_t wlen = 0;
    for (auto& p : withdrawn4) {
        WithdrawnRoute w;
        w.bits = p.len;
        w.prefix = bytes_of(p);
        wlen += 1 + w.prefix.size();
        u.withdrawn_routes.data.push_back(std::move(w));
    }
    u.withdrawn_routes.len = std::uint16_t(wlen);
    std::size_t alen = 0;
    for (auto& pa : attrs) alen += attr_size(pa);
    u.path_attr.len = std::uint16_t(alen);
    u.path_attr.data = std::move(attrs);
    std::size_t nlen = 0;
    if (alen > 0) {
        std::vector<NetWorkReachabilityInfo> list;
        for (auto& p : nlri4) {
            NetWorkReachabilityInfo x;
            x.prefix_len = p.len;
            x.prefix = bytes_of(p);
            nlen += 1 + x.prefix.size();
            list.push_back(std::move(x));
        }
        must(u.network_reachability_info(std::move(list)), "NLRI");
    }
    BGPPacket pkt;
    pkt.header.type = BGPType::update;
    must(pkt.update(std::move(u)), "UPDATE");
    return encode_packet(pkt, header_size + 4 + wlen + alen + nlen, s);
}

PathAttribute mp_reach(const std::vector<Prefix>& v6, const std::array<std::uint8_t, 16>& nh) {
    MPReachNLRI mp;
    mp.address_family = AFI::IPv6;
    mp.sub_seq_addr_family_id = SAFI::Unicast;
    mp.next_hop_len = 16;
    must(mp.set_next_hop(std::vector<std::uint8_t>(nh.begin(), nh.end())), "MP_REACH_NLRI next hop");
    std::vector<NetWorkReachabilityInfo> list;
    std::size_t n = 5 + 16;
    for (auto& p : v6) {
        NetWorkReachabilityInfo x;
        x.prefix_len = p.len;
        x.prefix = bytes_of(p);
        n += 1 + x.prefix.size();
        list.push_back(std::move(x));
    }
    must(mp.nlri(std::move(list)), "MP_REACH_NLRI nlri");
    auto pa = attr(MP_REACH, n);
    must(pa.mp_reach_nlri(std::move(mp)), "MP_REACH_NLRI");
    return pa;
}

PathAttribute mp_unreach(const std::vector<Prefix>& v6) {
    MPUnreachNLRI mp;
    mp.address_family = AFI::IPv6;
    mp.sub_seq_addr_family_id = SAFI::Unicast;
    std::vector<NetWorkReachabilityInfo> list;
    std::size_t n = 3;
    for (auto& p : v6) {
        NetWorkReachabilityInfo x;
        x.prefix_len = p.len;
        x.prefix = bytes_of(p);
        n += 1 + x.prefix.size();
        list.push_back(std::move(x));
    }
    must(mp.nlri(std::move(list)), "MP_UNREACH_NLRI nlri");
    auto pa = attr(MP_UNREACH, n);
    must(pa.mp_unreach_nlri(std::move(mp)), "MP_UNREACH_NLRI");
    return pa;
}

// cut a list of prefixes into runs whose encoded size (1 + bytes each) fits in room
std::vector<std::vector<Prefix>> chunks(const std::vector<Prefix>& all, std::size_t room) {
    std::vector<std::vector<Prefix>> out;
    std::vector<Prefix> cur;
    std::size_t used = 0;
    for (auto& p : all) {
        std::size_t n = 1 + prefix_bytes(p.len);
        if (used + n > room && !cur.empty()) {
            out.push_back(std::move(cur));
            cur.clear();
            used = 0;
        }
        cur.push_back(p);
        used += n;
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

}  // namespace

// --- the interface ---

std::string hex(const std::uint8_t* p, std::size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (std::size_t i = 0; i < n; i++) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

Frame frame(const std::uint8_t* data, std::size_t size) {
    if (size < header_size) return {};
    std::size_t length = 0;
    if (auto e = check_header(data, length)) return {std::nullopt, std::move(e)};
    if (size < length) return {};
    return {length, std::nullopt};
}

Decoded decode(const std::uint8_t* p, std::size_t n, const Session& s) {
    Frame f = frame(p, n);
    if (f.error) return {std::nullopt, f.error};
    if (!f.length || *f.length != n) return {std::nullopt, reset(1, 2, "decode: not one whole message")};
    BGPSessionState st{s.four_octet_as};
    Type t = static_cast<Type>(p[18]);
    if (t == Type::open) return decode_open(p, n, st);
    if (t == Type::update) {
        UpdateDecoder d{p + header_size, n - header_size, s, st, {}, {}, {}, {}, {}};
        d.m.type = Type::update;
        d.run();
        if (d.fatal) return {std::nullopt, d.fatal};
        return {std::move(d.m), std::nullopt};
    }
    BGPPacket pkt;
    BGPSessionStateRuntimeState rs{};
    auto r = reader_of(p, n);
    if (auto e = pkt.decode_impl(r, st, rs)) {
        return {std::nullopt, reset(1, 0, text(e))};
    }
    Message m;
    m.type = t;
    if (const auto* no = pkt.notification()) {
        m.notification = Notification{no->code, no->subcode, no->data};
    }
    else if (const auto* rr = pkt.route_refresh()) {
        m.route_refresh = RouteRefresh{static_cast<Afi>(rr->afi), static_cast<std::uint8_t>(rr->safi)};
    }
    return {std::move(m), std::nullopt};
}

Bytes encode_open(const Open& o) {
    std::vector<Capability> caps;
    auto mp = [&](AFI afi) {
        Capability c;
        c.code = CapabilityCode::multiprotocol;
        c.len = 4;
        must(c.multi_protocol(MultiProtocolCapability{afi, 0, SAFI::Unicast}), "multiprotocol capability");
        caps.push_back(std::move(c));
    };
    if (o.caps.ipv4_unicast) mp(AFI::IPv4);
    if (o.caps.ipv6_unicast) mp(AFI::IPv6);
    if (o.caps.route_refresh) {
        Capability c;
        c.code = CapabilityCode::route_refresh;
        c.len = 0;
        caps.push_back(std::move(c));
    }
    if (o.caps.four_octet_as) {
        Capability c;
        c.code = CapabilityCode::four_octet_as;
        c.len = 4;
        must(c.four_octet_as(*o.caps.four_octet_as), "4-octet AS capability");
        caps.push_back(std::move(c));
    }
    std::size_t clen = 0;
    for (auto& c : caps) clen += 2 + c.len;
    ::Open op;
    op.version = o.version;
    op.as = o.my_as;
    op.hold = o.hold;
    op.id = o.id;
    if (!caps.empty()) {
        BGPOption opt;
        opt.type = BGPOptionType::capability;
        opt.len = std::uint8_t(clen);
        must(opt.capability(std::move(caps)), "capabilities");
        op.options.push_back(std::move(opt));
        op.optlen = std::uint8_t(2 + clen);
    }
    std::size_t length = header_size + 10 + op.optlen;
    BGPPacket pkt;
    pkt.header.type = BGPType::open;
    must(pkt.open(std::move(op)), "OPEN");
    return encode_packet(pkt, length, Session{});
}

Bytes encode_keepalive() {
    BGPPacket pkt;
    pkt.header.type = BGPType::keepalive;
    return encode_packet(pkt, header_size, Session{});
}

Bytes encode_notification(const Notification& n) {
    ::Notification no;
    no.code = n.code;
    no.subcode = n.subcode;
    no.data = n.data;
    BGPPacket pkt;
    pkt.header.type = BGPType::notification;
    must(pkt.notification(std::move(no)), "NOTIFICATION");
    return encode_packet(pkt, header_size + 2 + n.data.size(), Session{});
}

Bytes encode_route_refresh(const RouteRefresh& r) {
    ::RouteRefresh rr;
    rr.afi = static_cast<AFI>(r.afi);
    rr.safi = static_cast<SAFI>(r.safi);
    BGPPacket pkt;
    pkt.header.type = BGPType::route_refresh;
    must(pkt.route_refresh(rr), "ROUTE-REFRESH");
    return encode_packet(pkt, header_size + 4, Session{});
}

std::vector<Bytes> encode_updates(const std::vector<Prefix>& withdrawn, const std::vector<Prefix>& nlri,
                                  const Attributes& attrs, const Session& s) {
    std::vector<Bytes> out;
    std::vector<Prefix> w4, w6, n4, n6;
    for (auto& p : withdrawn) (p.afi == Afi::ipv4 ? w4 : w6).push_back(p);
    for (auto& p : nlri) (p.afi == Afi::ipv4 ? n4 : n6).push_back(p);
    constexpr std::size_t room = max_message_size - header_size - 4;
    for (auto& c : chunks(w4, room)) out.push_back(encode_update(c, {}, {}, s));
    for (auto& c : chunks(w6, room - 3 - 3)) {
        std::vector<PathAttribute> a;
        a.push_back(mp_unreach(c));
        out.push_back(encode_update({}, std::move(a), {}, s));
    }
    BGPSessionState st{s.four_octet_as};
    if (!n4.empty()) {
        auto base = attributes_of(attrs, s, true, st);
        std::size_t alen = 0;
        for (auto& pa : base) alen += attr_size(pa);
        for (auto& c : chunks(n4, room - alen)) out.push_back(encode_update({}, base, c, s));
    }
    if (!n6.empty()) {
        auto base = attributes_of(attrs, s, false, st);
        std::size_t alen = 0;
        for (auto& pa : base) alen += attr_size(pa);
        std::size_t mp_fixed = 4 + 5 + 16;  // an extended header, then AFI, SAFI, next hop length, next hop, reserved
        for (auto& c : chunks(n6, room - alen - mp_fixed)) {
            auto a = base;
            a.insert(a.begin(), mp_reach(c, attrs.next_hop6));  // MP_REACH_NLRI first (RFC 7606 5.1)
            out.push_back(encode_update({}, std::move(a), {}, s));
        }
    }
    return out;
}

// --- values ---

std::string Prefix::str() const {
    char buf[64];
    if (afi == Afi::ipv4) {
        std::snprintf(buf, sizeof buf, "%u.%u.%u.%u/%u", addr[0], addr[1], addr[2], addr[3], len);
        return buf;
    }
    std::string s;
    for (int i = 0; i < 16; i += 2) {
        std::snprintf(buf, sizeof buf, "%s%x", i ? ":" : "", addr[i] << 8 | addr[i + 1]);
        s += buf;
    }
    return s + "/" + std::to_string(len);
}

std::optional<Prefix> Prefix::parse(std::string_view s) {
    auto slash = s.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    std::string a(s.substr(0, slash));
    int bits = std::atoi(std::string(s.substr(slash + 1)).c_str());
    Prefix p;
    if (a.find(':') == std::string::npos) {
        unsigned x[4];
        char end;
        if (std::sscanf(a.c_str(), "%u.%u.%u.%u%c", &x[0], &x[1], &x[2], &x[3], &end) != 4 || bits < 0 || bits > 32) return std::nullopt;
        for (int i = 0; i < 4; i++) {
            if (x[i] > 255) return std::nullopt;
            p.addr[i] = std::uint8_t(x[i]);
        }
        p.afi = Afi::ipv4;
    }
    else {
        // groups, with one "::" at most
        std::vector<std::uint16_t> head, tail;
        auto dc = a.find("::");
        auto groups = [](std::string_view g, std::vector<std::uint16_t>& out) {
            while (!g.empty()) {
                auto c = g.find(':');
                out.push_back(std::uint16_t(std::strtoul(std::string(g.substr(0, c)).c_str(), nullptr, 16)));
                if (c == std::string_view::npos) break;
                g.remove_prefix(c + 1);
            }
        };
        if (dc == std::string::npos) groups(a, head);
        else {
            groups(std::string_view(a).substr(0, dc), head);
            groups(std::string_view(a).substr(dc + 2), tail);
        }
        if (head.size() + tail.size() > 8 || (dc == std::string::npos && head.size() != 8) || bits < 0 || bits > 128) return std::nullopt;
        std::vector<std::uint16_t> all = head;
        all.resize(8 - tail.size(), 0);
        all.insert(all.end(), tail.begin(), tail.end());
        for (int i = 0; i < 8; i++) {
            p.addr[i * 2] = std::uint8_t(all[i] >> 8);
            p.addr[i * 2 + 1] = std::uint8_t(all[i]);
        }
        p.afi = Afi::ipv6;
    }
    Prefix q = prefix_of(p.afi, std::uint8_t(bits), std::vector<std::uint8_t>(p.addr.begin(), p.addr.end()));
    return q;
}

std::size_t Attributes::path_length() const {
    std::size_t n = 0;
    for (auto& sg : as_path) n += sg.type == SegmentType::as_set ? 1 : sg.as.size();
    return n;
}

bool Attributes::path_has(std::uint32_t as) const {
    for (auto& sg : as_path)
        for (auto x : sg.as)
            if (x == as) return true;
    return false;
}

std::string Attributes::path_str() const {
    std::string s;
    for (auto& sg : as_path) {
        if (!s.empty()) s += ' ';
        if (sg.type == SegmentType::as_set) s += '{';
        for (std::size_t i = 0; i < sg.as.size(); i++) s += (i ? " " : "") + std::to_string(sg.as[i]);
        if (sg.type == SegmentType::as_set) s += '}';
    }
    return s;
}

}  // namespace bgp
