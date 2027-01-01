// The messages of BGP-4 as the speaker uses them, and the way to and from bytes.
// wire.cpp is the one file that includes the code generated from example/bgp.bgn.
#pragma once
#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace bgp {

using Bytes = std::vector<std::uint8_t>;

constexpr std::size_t header_size = 19;
constexpr std::size_t max_message_size = 4096;  // RFC 4271 4.1
constexpr std::uint16_t as_trans = 23456;       // RFC 6793 9

enum class Afi : std::uint16_t { ipv4 = 1, ipv6 = 2 };
constexpr std::uint8_t safi_unicast = 1;

struct Prefix {
    Afi afi = Afi::ipv4;
    std::uint8_t len = 0;
    std::array<std::uint8_t, 16> addr{};  // the bits after len are zero
    auto operator<=>(const Prefix&) const = default;
    std::string str() const;
    static std::optional<Prefix> parse(std::string_view s);  // "10.0.0.0/8", "2001:db8::/32"
};

enum class SegmentType : std::uint8_t { as_set = 1, as_sequence = 2 };
struct Segment {
    SegmentType type = SegmentType::as_sequence;
    std::vector<std::uint32_t> as;
    bool operator==(const Segment&) const = default;
};

enum class Origin : std::uint8_t { igp = 0, egp = 1, incomplete = 2 };

struct RawAttribute {  // an optional transitive attribute that the speaker does not know; passed on with the partial bit
    std::uint8_t flags = 0;
    std::uint8_t code = 0;
    Bytes value;
    bool operator==(const RawAttribute&) const = default;
};

struct Attributes {
    Origin origin = Origin::igp;
    std::vector<Segment> as_path;
    std::array<std::uint8_t, 4> next_hop{};      // IPv4 routes (NEXT_HOP)
    std::array<std::uint8_t, 16> next_hop6{};    // IPv6 routes (MP_REACH_NLRI)
    std::optional<std::uint32_t> med;
    std::optional<std::uint32_t> local_pref;
    bool atomic_aggregate = false;
    std::optional<std::pair<std::uint32_t, std::array<std::uint8_t, 4>>> aggregator;
    std::vector<std::uint32_t> communities;
    std::vector<RawAttribute> unknown;
    bool operator==(const Attributes&) const = default;
    std::size_t path_length() const;  // an AS_SET counts as 1 (RFC 4271 9.1.2.2)
    bool path_has(std::uint32_t as) const;
    std::string path_str() const;
};

// the capabilities of an OPEN
struct Capabilities {
    bool ipv4_unicast = false;
    bool ipv6_unicast = false;
    bool route_refresh = false;
    std::optional<std::uint32_t> four_octet_as;
    bool any_multiprotocol = false;  // an OPEN without multiprotocol capabilities means IPv4 unicast (RFC 4760 8)
};

struct Open {
    std::uint8_t version = 4;
    std::uint16_t my_as = 0;
    std::uint16_t hold = 0;
    std::uint32_t id = 0;
    Capabilities caps;
    std::vector<std::uint8_t> unsupported_params;  // the types of optional parameters other than capabilities
};

struct Update {
    std::vector<Prefix> withdrawn;  // IPv4 withdrawn routes and MP_UNREACH_NLRI
    std::vector<Prefix> nlri;       // IPv4 NLRI and MP_REACH_NLRI
    Attributes attrs;
};

struct Notification {
    std::uint8_t code = 0;
    std::uint8_t subcode = 0;
    Bytes data;
};

struct RouteRefresh {
    Afi afi = Afi::ipv4;
    std::uint8_t safi = safi_unicast;
};

// what a receiver has to do about an error (RFC 4271 6, RFC 7606 2)
enum class Action { none, attribute_discard, treat_as_withdraw, session_reset };

struct Error {
    Action action = Action::none;
    std::uint8_t code = 0, subcode = 0;  // the NOTIFICATION for a session reset
    Bytes data;
    std::string text;  // what the generated code said, and where
};

enum class Type : std::uint8_t { open = 1, update = 2, notification = 3, keepalive = 4, route_refresh = 5 };

// how the session decodes: the result of the two OPENs
struct Session {
    bool four_octet_as = false;
    bool ebgp = true;
};

// The length of the message at the start of data, once its header is there.
// nullopt: not enough bytes yet. An Error with session_reset: a header error (RFC 4271 6.1).
struct Frame {
    std::optional<std::size_t> length;
    std::optional<Error> error;
};
Frame frame(const std::uint8_t* data, std::size_t size);

struct Message {
    Type type = Type::keepalive;
    Open open;
    Update update;
    Notification notification;
    RouteRefresh route_refresh;
    std::vector<Error> errors;  // the update's errors that do not reset the session (the strongest decides)
};

// decode one whole message (the bytes of frame().length); an Error is a session reset
struct Decoded {
    std::optional<Message> msg;
    std::optional<Error> error;
};
Decoded decode(const std::uint8_t* data, std::size_t size, const Session& s);

Bytes encode_open(const Open& o);
Bytes encode_keepalive();
Bytes encode_notification(const Notification& n);
Bytes encode_route_refresh(const RouteRefresh& r);
// UPDATE messages of at most max_message_size: the withdrawn prefixes, then the nlri with attrs.
// peer_as4 false: the AS_PATH has 2-octet ASes (AS_TRANS for the large ones) and an AS4_PATH (RFC 6793 4.2.2).
std::vector<Bytes> encode_updates(const std::vector<Prefix>& withdrawn, const std::vector<Prefix>& nlri,
                                  const Attributes& attrs, const Session& s);

std::string hex(const std::uint8_t* p, std::size_t n);

}  // namespace bgp
