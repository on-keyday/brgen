// The tests of bgp-speaker: the messages (wire), RFC 7606 on malformed UPDATEs, and sessions on 127.0.0.1.
// Usage: test [name...]   (no name: all)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>

#include "../src/speaker.hpp"
#include "../src/wire.hpp"

using namespace bgp;
using namespace std::chrono_literals;

static int failures = 0;
static std::string current;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::printf("  FAIL %s:%d: %s\n", current.c_str(), __LINE__, #cond);          \
            failures++;                                                                  \
        }                                                                                \
    } while (0)

static Bytes unhex(std::string_view s) {
    Bytes b;
    int hi = -1;
    for (char ch : s) {
        int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (v < 0) continue;
        if (hi < 0) hi = v;
        else b.push_back(std::uint8_t(hi << 4 | v)), hi = -1;
    }
    return b;
}

static Bytes message(std::uint8_t type, const Bytes& body) {
    Bytes m(16, 0xff);
    std::size_t len = 19 + body.size();
    m.push_back(std::uint8_t(len >> 8));
    m.push_back(std::uint8_t(len));
    m.push_back(type);
    m.insert(m.end(), body.begin(), body.end());
    return m;
}

// an UPDATE body from its parts: withdrawn, attributes, nlri
static Bytes update_body(const Bytes& withdrawn, const Bytes& attrs, const Bytes& nlri) {
    Bytes b{std::uint8_t(withdrawn.size() >> 8), std::uint8_t(withdrawn.size())};
    b.insert(b.end(), withdrawn.begin(), withdrawn.end());
    b.push_back(std::uint8_t(attrs.size() >> 8));
    b.push_back(std::uint8_t(attrs.size()));
    b.insert(b.end(), attrs.begin(), attrs.end());
    b.insert(b.end(), nlri.begin(), nlri.end());
    return b;
}

static Prefix P(const char* s) {
    return *Prefix::parse(s);
}

static Decoded dec(const Bytes& m, Session s = {}) {
    return decode(m.data(), m.size(), s);
}

static Action worst(const Decoded& d) {
    if (d.error) return d.error->action;
    Action a = Action::none;
    for (auto& e : d.msg->errors) a = std::max(a, e.action);
    return a;
}

// the good attributes: ORIGIN IGP, AS_PATH 65100, NEXT_HOP 127.0.0.1
static const char* good_attrs = "40010100 400204 0201fe4c 4003047f000001";

// an UPDATE of exactly 4096 octets: /24 prefixes of 10.x.y.0, then one shorter prefix for the octets left
static Bytes update_4096(const Bytes& attrs, int* count = nullptr) {
    Bytes nlri;
    int n = 0;
    std::size_t room = 4096 - 19 - 4 - attrs.size();
    while (nlri.size() + 4 <= room) {
        nlri.push_back(24);
        nlri.push_back(10);
        nlri.push_back(std::uint8_t(n >> 8));
        nlri.push_back(std::uint8_t(n));
        n++;
    }
    std::size_t left = room - nlri.size();
    if (left == 1) nlri.push_back(0), n++;                                     // 0.0.0.0/0
    if (left == 2) nlri.push_back(8), nlri.push_back(11), n++;                 // 11.0.0.0/8
    if (left == 3) nlri.push_back(16), nlri.push_back(12), nlri.push_back(1), n++;  // 12.1.0.0/16
    if (count) *count = n;
    return message(2, update_body({}, attrs, nlri));
}

// --- wire ---

static void wire_open() {
    Open o;
    o.my_as = as_trans;
    o.hold = 9;
    o.id = 0x0a000001;
    o.caps.ipv4_unicast = o.caps.ipv6_unicast = o.caps.route_refresh = true;
    o.caps.four_octet_as = 4200000000u;
    Bytes b = encode_open(o);
    auto d = dec(b);
    CHECK(d.msg && d.msg->type == Type::open);
    if (!d.msg) return;
    auto& g = d.msg->open;
    CHECK(g.my_as == as_trans && g.hold == 9 && g.id == 0x0a000001);
    CHECK(g.caps.ipv4_unicast && g.caps.ipv6_unicast && g.caps.route_refresh);
    CHECK(g.caps.four_octet_as == 4200000000u);
    // the same bytes as the input bgp_open_capabilities of the .bgn, but with IPv6 too and hold 9
    auto k = dec(encode_keepalive());
    CHECK(k.msg && k.msg->type == Type::keepalive);
    auto n = dec(encode_notification(Notification{6, 2, {1, 2}}));
    CHECK(n.msg && n.msg->notification.code == 6 && n.msg->notification.subcode == 2 && n.msg->notification.data == Bytes({1, 2}));
    auto r = dec(encode_route_refresh(RouteRefresh{Afi::ipv6, 1}));
    CHECK(r.msg && r.msg->type == Type::route_refresh && r.msg->route_refresh.afi == Afi::ipv6);
}

static void wire_open_errors() {
    // hold time 1: the .bgn refuses it; the speaker answers 2/6 (RFC 4271 6.2)
    auto h = dec(message(1, unhex("04 fde8 0001 0a000001 00")));
    CHECK(h.error && h.error->code == 2 && h.error->subcode == 6);
    auto v = dec(message(1, unhex("03 fde8 00b4 0a000001 00")));
    CHECK(v.error && v.error->code == 2 && v.error->subcode == 1 && v.error->data == Bytes({0, 4}));
    auto id = dec(message(1, unhex("04 fde8 00b4 00000000 00")));
    CHECK(id.error && id.error->code == 2 && id.error->subcode == 3);
    // optional parameters longer than the message
    auto o = dec(message(1, unhex("04 fde8 00b4 0a000001 09 0206 01040001")));
    CHECK(o.error && o.error->code == 2);
}

static void wire_header_errors() {
    Bytes m = message(4, {});
    m[3] = 0;
    auto f = frame(m.data(), m.size());
    CHECK(f.error && f.error->code == 1 && f.error->subcode == 1);
    Bytes t = message(9, {});
    f = frame(t.data(), t.size());
    CHECK(f.error && f.error->code == 1 && f.error->subcode == 3 && f.error->data == Bytes({9}));
    Bytes k = message(4, {0});  // KEEPALIVE of 20 octets
    f = frame(k.data(), k.size());
    CHECK(f.error && f.error->code == 1 && f.error->subcode == 2 && f.error->data == Bytes({0, 20}));
    // not all there yet: no length, no error
    f = frame(m.data(), 10);
    CHECK(!f.error && !f.length);
}

static void wire_updates() {
    std::vector<Prefix> v4, v6;
    for (int i = 0; i < 3000; i++) {
        Prefix p;
        p.afi = Afi::ipv4;
        p.len = 24;
        p.addr[0] = 10;
        p.addr[1] = std::uint8_t(i >> 8);
        p.addr[2] = std::uint8_t(i);
        v4.push_back(p);
    }
    for (int i = 0; i < 500; i++) {
        Prefix p = P("2001:db8::/48");
        p.addr[4] = std::uint8_t(i >> 8);
        p.addr[5] = std::uint8_t(i);
        v6.push_back(p);
    }
    Attributes a;
    a.as_path = {Segment{SegmentType::as_sequence, {65001, 4200000000u}}, Segment{SegmentType::as_set, {1, 2}}};
    a.next_hop = {127, 0, 0, 1};
    a.next_hop6 = P("::1/128").addr;
    a.med = 7;
    a.communities = {0xfde80001};
    a.aggregator = std::make_pair(4200000000u, std::array<std::uint8_t, 4>{192, 0, 2, 1});
    std::vector<Prefix> all = v4;
    all.insert(all.end(), v6.begin(), v6.end());
    for (bool as4 : {true, false}) {
        Session s{as4, true};
        auto msgs = encode_updates({}, all, a, s);
        std::vector<Prefix> got;
        bool fit = true, same = true;
        for (auto& b : msgs) {
            fit &= b.size() <= max_message_size;
            auto d = dec(b, s);
            if (!d.msg || !d.msg->errors.empty()) {
                same = false;
                continue;
            }
            got.insert(got.end(), d.msg->update.nlri.begin(), d.msg->update.nlri.end());
            Attributes g = d.msg->update.attrs;
            same &= g.as_path == a.as_path && g.med == a.med && g.communities == a.communities && g.aggregator == a.aggregator;
        }
        CHECK(fit);
        CHECK(same);
        CHECK(got == all);
        auto w = encode_updates(all, {}, Attributes{}, s);
        std::vector<Prefix> gone;
        for (auto& b : w) {
            auto d = dec(b, s);
            if (d.msg) gone.insert(gone.end(), d.msg->update.withdrawn.begin(), d.msg->update.withdrawn.end());
        }
        CHECK(gone == all);
    }
}

static void wire_as4_path() {
    // RFC 6793 4.2.2 and 4.2.3: to a speaker without 4-octet ASes, AS_TRANS in AS_PATH and the real path in AS4_PATH
    Attributes a;
    a.as_path = {Segment{SegmentType::as_sequence, {65002, 4200000001u}}};
    a.next_hop = {127, 0, 0, 1};
    Session old{false, true};
    auto msgs = encode_updates({}, {P("10.1.0.0/16")}, a, old);
    CHECK(msgs.size() == 1);
    std::string h = hex(msgs[0].data(), msgs[0].size());
    CHECK(h.find("400206" "0202" "fdea" "5ba0") != std::string::npos);        // AS_PATH 65002 AS_TRANS
    CHECK(h.find("c0110a" "0202" "0000fdea" "fa56ea01") != std::string::npos);  // AS4_PATH
    auto d = dec(msgs[0], old);
    CHECK(d.msg && d.msg->update.attrs.as_path == a.as_path);
    // a path in which an old speaker put itself in front: 65003 65002 AS_TRANS and AS4_PATH 65002 4200000001
    Bytes attrs = unhex("40010100 400208 0203fdebfdea5ba0 4003047f000001 c0110a 0202 0000fdea fa56ea01");
    auto e = dec(message(2, update_body({}, attrs, unhex("080a"))), old);
    CHECK(e.msg && e.msg->update.attrs.path_str() == "65003 65002 4200000001");
}

static void wire_4096() {
    // an UPDATE of exactly 4096 octets, then one of 4097 (RFC 4271 4.1, 6.1)
    Bytes m = update_4096(unhex(good_attrs));
    CHECK(m.size() == 4096);
    auto d = dec(m);
    CHECK(d.msg && d.msg->errors.empty());
    Bytes big = m;
    big.push_back(0);
    big[16] = 0x10;
    big[17] = 0x01;
    auto f = frame(big.data(), big.size());
    CHECK(f.error && f.error->code == 1 && f.error->subcode == 2 && f.error->data == Bytes({0x10, 0x01}));
}

struct Case {
    const char* name;
    const char* attrs;
    const char* nlri;
    Action action;
    std::uint8_t code = 0, subcode = 0;
    const char* withdrawn = "";
};

static void rfc7606() {
    Case cases[] = {
        {"good", good_attrs, "080a", Action::none},
        {"ORIGIN of 2 octets (7.1)", "40010200 00 400204 0201fe4c 4003047f000001", "080a", Action::treat_as_withdraw},
        {"ORIGIN 5 (7.1)", "40010105 400204 0201fe4c 4003047f000001", "080a", Action::treat_as_withdraw},
        {"ORIGIN flagged optional (3 (c))", "c0010100 400204 0201fe4c 4003047f000001", "080a", Action::treat_as_withdraw},
        {"AS_PATH segment past the attribute (7.2)", "40010100 400204 0202fe4c 4003047f000001", "080a", Action::treat_as_withdraw},
        {"AS_PATH segment type 9 (7.2)", "40010100 400204 0901fe4c 4003047f000001", "080a", Action::treat_as_withdraw},
        {"NEXT_HOP of 3 octets (7.3)", "40010100 400204 0201fe4c 4003037f0000", "080a", Action::treat_as_withdraw},
        {"no NEXT_HOP (3 (d))", "40010100 400204 0201fe4c", "080a", Action::treat_as_withdraw},
        {"MED of 2 octets (7.4)", "40010100 400204 0201fe4c 4003047f000001 80040200 01", "080a", Action::treat_as_withdraw},
        {"ATOMIC_AGGREGATE of 1 octet (7.6)", "40010100 400204 0201fe4c 4003047f000001 40060100", "080a", Action::attribute_discard},
        {"AGGREGATOR of 5 octets (7.7)", "40010100 400204 0201fe4c 4003047f000001 c00705 fe4c c00002", "080a", Action::attribute_discard},
        {"COMMUNITIES of 6 octets (7.8)", "40010100 400204 0201fe4c 4003047f000001 c00806 000000010000", "080a", Action::treat_as_withdraw},
        {"an attribute past the attributes (4)", "40010100 400204 0201fe4c 4003087f000001", "080a", Action::treat_as_withdraw},
        {"2 octets left in the attributes (4)", "40010100 400204 0201fe4c 4003047f000001 4001", "080a", Action::treat_as_withdraw},
        {"AS4_PATH malformed (RFC 6793 6)", "40010100 400204 0201fe4c 4003047f000001 c01103 020100", "080a", Action::attribute_discard},
        {"ORIGIN twice: the second is discarded (3 (g))", "40010100 400204 0201fe4c 4003047f000001 40010102", "080a", Action::none},
        {"an optional transitive attribute that is not known", "40010100 400204 0201fe4c 4003047f000001 c0630201 02", "080a", Action::none},
        {"an unrecognized well-known attribute (RFC 4271 6.3)", "40010100 400204 0201fe4c 4003047f000001 40630100", "080a", Action::session_reset, 3, 2},
        {"MP_REACH_NLRI cut (5.3)", "40010100 400204 0201fe4c 800e05 0002011000", "", Action::session_reset, 3, 9},
        {"MP_REACH_NLRI twice (3 (g))", "800e15 00020110 00000000000000000000000000000001 00 800e15 00020110 00000000000000000000000000000001 00 40010100 400204 0201fe4c", "", Action::session_reset, 3, 1},
        {"NLRI /33 (RFC 4271 6.3)", good_attrs, "21 0a0a0a0a0a", Action::session_reset, 3, 10},
        {"NLRI past the message", good_attrs, "18 0a0a", Action::session_reset, 3, 10},
        {"withdrawn /40", good_attrs, "", Action::session_reset, 3, 10, "28 0a0a0a0a0a"},
    };
    for (auto& c : cases) {
        auto d = dec(message(2, update_body(unhex(c.withdrawn), unhex(c.attrs), unhex(c.nlri))));
        Action a = worst(d);
        bool ok = a == c.action && (!d.error || (d.error->code == c.code && d.error->subcode == c.subcode));
        if (!ok) {
            std::printf("  FAIL rfc7606: %s: action %d, expected %d", c.name, int(a), int(c.action));
            if (d.error) std::printf(" (NOTIFICATION %u/%u: %s)", d.error->code, d.error->subcode, d.error->text.c_str());
            std::printf("\n");
            failures++;
        }
    }
    // the withdrawn routes length past the message, the total attribute length past the message
    auto w = dec(message(2, unhex("0010 0a0a")));
    CHECK(w.error && w.error->code == 3 && w.error->subcode == 1);
    auto t = dec(message(2, unhex("0000 0010 40010100")));
    CHECK(t.error && t.error->code == 3 && t.error->subcode == 1);
    // the attribute that is not known is passed on, with the partial bit (RFC 4271 9)
    auto u = dec(message(2, update_body({}, unhex("40010100 400204 0201fe4c 4003047f000001 c0630201 02"), unhex("080a"))));
    CHECK(u.msg && u.msg->update.attrs.unknown.size() == 1 && u.msg->update.attrs.unknown[0].code == 0x63);
    // AGGREGATOR discarded, the route stays
    auto g = dec(message(2, update_body({}, unhex("40010100 400204 0201fe4c 4003047f000001 c00705 fe4cc00002"), unhex("080a"))));
    CHECK(g.msg && g.msg->update.nlri.size() == 1 && !g.msg->update.attrs.aggregator);
    // LOCAL_PREF from an external peer is ignored, from an internal one kept (RFC 7606 7.5)
    Bytes lp = message(2, update_body({}, unhex("40010100 400204 0201fe4c 4003047f000001 40050400000064"), unhex("080a")));
    CHECK(dec(lp, Session{false, true}).msg->update.attrs.local_pref == std::nullopt);
    CHECK(dec(lp, Session{false, false}).msg->update.attrs.local_pref == 100u);
}

// --- sessions ---

static bool wait_for(const std::function<bool()>& f, std::chrono::milliseconds limit = 5000ms) {
    auto end = Clock::now() + limit;
    while (Clock::now() < end) {
        if (f()) return true;
        std::this_thread::sleep_for(20ms);
    }
    return f();
}

static Config conf(std::uint32_t as, std::uint32_t id) {
    Config c;
    c.as = as;
    c.id = id;
    c.connect_retry = 200ms;
    c.verbose = std::getenv("BGP_VERBOSE") != nullptr;
    return c;
}

static void two_speakers() {
    Config ca = conf(65001, 1), cb = conf(65002, 2);
    ca.peers = {{"b", 0, 65002}};
    cb.peers = {{"a", 0, 65001}};
    Speaker a(ca), b(cb);
    CHECK(a.listen() && b.listen());
    a.set_peer_port("b", b.port());
    b.set_peer_port("a", a.port());
    a.start();
    b.start();
    CHECK(wait_for([&] { return a.state("b") == State::established && b.state("a") == State::established; }));
    a.announce(P("10.0.0.0/8"));
    a.announce(P("2001:db8::/32"));
    CHECK(wait_for([&] { return b.loc_rib().size() == 2; }));
    auto rib = b.loc_rib();
    CHECK(rib.count(P("10.0.0.0/8")) && rib[P("10.0.0.0/8")].attrs.path_str() == "65001");
    CHECK(rib.count(P("2001:db8::/32")) && rib[P("2001:db8::/32")].attrs.next_hop6 == P("::1/128").addr);
    a.withdraw(P("10.0.0.0/8"));
    CHECK(wait_for([&] { return b.loc_rib().size() == 1; }));
    // both sides connect: one connection stays (RFC 4271 6.8). When one side is already Established as the
    // other side chooses by the identifiers, both connections can close once, and the next try stays.
    int established = 0;
    for (auto& e : a.events()) established += e.what == "established";
    CHECK(established >= 1 && established <= 2);
    CHECK(a.state("b") == State::established);
    // route refresh (RFC 2918): a sends its routes again
    auto before = b.stats().updates_received;
    CHECK(b.request_refresh("a", Afi::ipv6));
    CHECK(wait_for([&] { return b.stats().updates_received > before; }));
    a.close_peer("b");
    CHECK(wait_for([&] { return b.loc_rib().empty(); }));
    bool cease = false;
    for (auto& e : b.events()) cease |= e.what == "received NOTIFICATION" && e.code == 6 && e.subcode == 2;
    CHECK(cease);
}

static void three_speakers() {
    // a triangle: c prefers the direct path from a; when a-c goes down, the path through b
    Config ca = conf(65001, 1), cb = conf(65002, 2), cc = conf(65003, 3);
    ca.peers = {{"b", 0, 65002}, {"c", 0, 65003}};
    cb.peers = {{"a", 0, 65001}, {"c", 0, 65003}};
    cc.peers = {{"a", 0, 65001, true}, {"b", 0, 65002, true}};
    Speaker a(ca), b(cb), c(cc);
    CHECK(a.listen() && b.listen() && c.listen());
    a.set_peer_port("b", b.port());
    a.set_peer_port("c", c.port());
    b.set_peer_port("a", a.port());
    b.set_peer_port("c", c.port());
    a.start();
    b.start();
    c.start();
    CHECK(wait_for([&] { return c.state("a") == State::established && c.state("b") == State::established && a.state("b") == State::established; }));
    a.announce(P("192.0.2.0/24"));
    CHECK(wait_for([&] { auto r = c.loc_rib(); return r.count(P("192.0.2.0/24")) && c.adj_rib_in("b").size() == 1; }));
    CHECK(c.loc_rib()[P("192.0.2.0/24")].attrs.path_str() == "65001");
    a.close_peer("c");
    CHECK(wait_for([&] { auto r = c.loc_rib(); return r.count(P("192.0.2.0/24")) && r[P("192.0.2.0/24")].attrs.path_str() == "65002 65001"; }));
    // a route with c's own AS is not taken (RFC 4271 9.1.2): b does not send c's route back to c
    c.announce(P("198.51.100.0/24"));
    CHECK(wait_for([&] { return a.loc_rib().count(P("198.51.100.0/24")) == 1; }));
    CHECK(a.loc_rib()[P("198.51.100.0/24")].attrs.path_str() == "65002 65003");
}

static void old_speaker_in_the_middle() {
    // a (AS 4200000001) - b (AS 65002, without 4-octet AS numbers) - c (AS 65003): c sees the real path (RFC 6793 4.2)
    Config ca = conf(4200000001u, 1), cb = conf(65002, 2), cc = conf(65003, 3);
    cb.four_octet_as = false;
    ca.peers = {{"b", 0, 65002}};
    cb.peers = {{"a", 0, as_trans, true}, {"c", 0, 65003, true}};
    cc.peers = {{"b", 0, 65002}};
    Speaker a(ca), b(cb), c(cc);
    CHECK(a.listen() && b.listen() && c.listen());
    a.set_peer_port("b", b.port());
    c.set_peer_port("b", b.port());
    a.start();
    b.start();
    c.start();
    CHECK(wait_for([&] { return b.state("a") == State::established && c.state("b") == State::established; }));
    a.announce(P("203.0.113.0/24"));
    CHECK(wait_for([&] { return c.loc_rib().count(P("203.0.113.0/24")) == 1; }));
    CHECK(c.loc_rib()[P("203.0.113.0/24")].attrs.path_str() == "65002 4200000001");
    CHECK(b.loc_rib()[P("203.0.113.0/24")].attrs.path_str() == "4200000001");
}

// a peer written by hand: raw bytes on a socket
struct Raw {
    int fd = -1;
    Bytes in;
    explicit Raw(std::uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
            ::close(fd);
            fd = -1;
        }
    }
    ~Raw() {
        if (fd >= 0) ::close(fd);
    }
    void send(const Bytes& b, std::size_t piece = 0) {
        if (!piece) piece = b.size();
        for (std::size_t i = 0; i < b.size(); i += piece) {
            ::send(fd, b.data() + i, std::min(piece, b.size() - i), MSG_NOSIGNAL);
            if (piece < b.size()) std::this_thread::sleep_for(1ms);
        }
    }
    // the next message, or nullopt when the connection is closed or nothing comes in time
    std::optional<Message> next(std::chrono::milliseconds limit = 3000ms, bool* closed = nullptr) {
        auto end = Clock::now() + limit;
        for (;;) {
            Frame f = frame(in.data(), in.size());
            if (f.length) {
                Bytes m(in.begin(), in.begin() + *f.length);
                in.erase(in.begin(), in.begin() + *f.length);
                auto d = decode(m.data(), m.size(), Session{true, true});
                return d.msg;
            }
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
            if (left <= 0) return std::nullopt;
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, int(left)) <= 0) continue;
            std::uint8_t buf[8192];
            ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n <= 0) {
                if (closed) *closed = true;
                return std::nullopt;
            }
            in.insert(in.end(), buf, buf + n);
        }
    }
    std::optional<Message> next_of(Type t, std::chrono::milliseconds limit = 3000ms) {
        auto end = Clock::now() + limit;
        while (Clock::now() < end) {
            auto m = next(std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()));
            if (!m) return std::nullopt;
            if (m->type == t) return m;
        }
        return std::nullopt;
    }
};

static Bytes raw_open(std::uint16_t as, std::uint16_t hold, const char* caps = "0206 01040001 0001") {
    Bytes body = unhex("04");
    body.push_back(std::uint8_t(as >> 8));
    body.push_back(std::uint8_t(as));
    body.push_back(std::uint8_t(hold >> 8));
    body.push_back(std::uint8_t(hold));
    Bytes rest = unhex(std::string("0a000063") + "00" + caps);
    rest[4] = std::uint8_t(rest.size() - 5);
    body.insert(body.end(), rest.begin(), rest.end());
    return message(1, body);
}

// a speaker of AS 65001 with a passive peer "raw" of AS 65100 (0xfe4c)
struct WithRaw {
    Speaker s;
    explicit WithRaw(std::uint16_t hold = 90) : s([&] {
        Config c = conf(65001, 1);
        c.hold = hold;
        c.peers = {{"raw", 0, 65100, true}};
        return c;
    }()) {
        s.listen();
        s.start();
    }
};

static bool establish(Raw& r, std::uint16_t hold = 90, std::size_t piece = 0) {
    r.send(raw_open(65100, hold), piece);
    auto o = r.next_of(Type::open);
    if (!o) return false;
    r.send(encode_keepalive(), piece);
    return r.next_of(Type::keepalive).has_value();
}

static std::optional<Notification> notification_of(Raw& r) {
    auto m = r.next_of(Type::notification);
    if (!m) return std::nullopt;
    return m->notification;
}

static void raw_pieces() {
    // the OPEN and the KEEPALIVE one octet at a time, then an UPDATE in pieces of 7 octets
    WithRaw w;
    Raw r(w.s.port());
    CHECK(establish(r, 90, 1));
    CHECK(wait_for([&] { return w.s.state("raw") == State::established; }));
    r.send(message(2, update_body({}, unhex(good_attrs), unhex("080a 100a01 18c00002"))), 7);
    CHECK(wait_for([&] { return w.s.adj_rib_in("raw").size() == 3; }));
}

static void raw_4096() {
    WithRaw w;
    Raw r(w.s.port());
    CHECK(establish(r));
    int n = 0;
    Bytes m = update_4096(unhex(good_attrs), &n);
    CHECK(m.size() == 4096);
    r.send(m, 1000);
    CHECK(wait_for([&] { return w.s.adj_rib_in("raw").size() >= std::size_t(n); }));
    CHECK(w.s.state("raw") == State::established);
    Bytes big = m;
    big.push_back(8);
    big.push_back(99);
    big[16] = 0x10;
    big[17] = 0x02;
    r.send(big);
    auto no = notification_of(r);
    CHECK(no && no->code == 1 && no->subcode == 2 && no->data == Bytes({0x10, 0x02}));
}

static void raw_malformed() {
    WithRaw w;
    Raw r(w.s.port());
    CHECK(establish(r));
    r.send(message(2, update_body({}, unhex(good_attrs), unhex("080a 080b"))));
    CHECK(wait_for([&] { return w.s.adj_rib_in("raw").size() == 2; }));
    // treat-as-withdraw: 10.0.0.0/8 goes, the session stays (RFC 7606 7.1)
    r.send(message(2, update_body({}, unhex("40010105 400204 0201fe4c 4003047f000001"), unhex("080a"))));
    CHECK(wait_for([&] { return w.s.adj_rib_in("raw").size() == 1; }));
    CHECK(w.s.state("raw") == State::established);
    // attribute discard: the route stays without AGGREGATOR (RFC 7606 7.7)
    r.send(message(2, update_body({}, unhex("40010100 400204 0201fe4c 4003047f000001 c00705 fe4cc00002"), unhex("080c"))));
    CHECK(wait_for([&] { return w.s.adj_rib_in("raw").size() == 2; }));
    // a keepalive still gets through
    r.send(encode_keepalive());
    // session reset: an NLRI of /33 (RFC 4271 6.3, RFC 7606 5.3)
    r.send(message(2, update_body({}, unhex(good_attrs), unhex("21 0a0a0a0a0a"))));
    auto no = notification_of(r);
    CHECK(no && no->code == 3 && no->subcode == 10);
    CHECK(wait_for([&] { return w.s.adj_rib_in("raw").empty(); }));
    bool treat = false, discard = false;
    for (auto& e : w.s.events()) {
        treat |= e.what == "treat-as-withdraw";
        discard |= e.what == "attribute discard";
    }
    CHECK(treat && discard);
}

static void raw_open_errors() {
    WithRaw w;
    {
        Raw r(w.s.port());
        r.send(raw_open(65099, 90, "0206 41040000fe4b"));
        auto no = notification_of(r);
        CHECK(no && no->code == 2 && no->subcode == 2);
    }
    {
        Raw r(w.s.port());
        Bytes o = raw_open(65100, 90);
        o[19 + 3] = 0;
        o[19 + 4] = 1;  // hold time 1
        r.send(o);
        auto no = notification_of(r);
        CHECK(no && no->code == 2 && no->subcode == 6);
    }
    {
        Raw r(w.s.port());
        r.send(message(9, {}));  // type 9
        auto no = notification_of(r);
        CHECK(no && no->code == 1 && no->subcode == 3 && no->data == Bytes({9}));
    }
    {
        Raw r(w.s.port());
        CHECK(establish(r));
        r.send(raw_open(65100, 90));  // an OPEN in Established (RFC 6608 3)
        auto no = notification_of(r);
        CHECK(no && no->code == 5 && no->subcode == 3);
    }
}

static void raw_hold_timer() {
    // hold time 3: after 3 seconds without a message, NOTIFICATION 4 (RFC 4271 6.5)
    WithRaw w(3);
    Raw r(w.s.port());
    CHECK(establish(r, 3));
    auto start = Clock::now();
    std::optional<Notification> no;
    while (Clock::now() - start < 6s) {
        auto m = r.next(6s);
        if (!m) break;
        if (m->type == Type::notification) {
            no = m->notification;
            break;
        }
    }
    auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    CHECK(no && no->code == 4);
    CHECK(took >= 2500 && took < 5000);
}

int main(int argc, char** argv) {
    std::pair<const char*, void (*)()> tests[] = {
        {"wire_open", wire_open},
        {"wire_open_errors", wire_open_errors},
        {"wire_header_errors", wire_header_errors},
        {"wire_updates", wire_updates},
        {"wire_as4_path", wire_as4_path},
        {"wire_4096", wire_4096},
        {"rfc7606", rfc7606},
        {"two_speakers", two_speakers},
        {"three_speakers", three_speakers},
        {"old_speaker_in_the_middle", old_speaker_in_the_middle},
        {"raw_pieces", raw_pieces},
        {"raw_4096", raw_4096},
        {"raw_malformed", raw_malformed},
        {"raw_open_errors", raw_open_errors},
        {"raw_hold_timer", raw_hold_timer},
    };
    int run = 0;
    for (auto& [name, f] : tests) {
        bool want = argc < 2;
        for (int i = 1; i < argc; i++) want |= std::strcmp(argv[i], name) == 0;
        if (!want) continue;
        current = name;
        int before = failures;
        auto t = Clock::now();
        f();
        run++;
        std::printf("%s %s (%lld ms)\n", failures == before ? "ok  " : "FAIL", name,
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count());
    }
    std::printf("%d tests, %d failed checks\n", run, failures);
    return failures ? 1 : 0;
}
