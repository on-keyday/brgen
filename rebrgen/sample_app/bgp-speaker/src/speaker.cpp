// The speaker: connections, the finite state machine of RFC 4271 8, the RIBs, the decision process of 9.1.
#include "speaker.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <set>
#include <sstream>

namespace bgp {

const char* state_name(State s) {
    switch (s) {
        case State::idle: return "Idle";
        case State::connect: return "Connect";
        case State::open_sent: return "OpenSent";
        case State::open_confirm: return "OpenConfirm";
        case State::established: return "Established";
    }
    return "?";
}

namespace {

constexpr std::uint32_t default_local_pref = 100;

int loopback_socket() {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    return fd;
}

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

}  // namespace

struct Speaker::Impl {
    struct Conn {
        int fd = -1;
        bool outgoing = false;
        int peer = -1;  // known from the start for an outgoing connection, from the OPEN for an incoming one
        State state = State::connect;
        Bytes in, out;
        bool closing = false;  // close when out is written
        Clock::time_point close_by{};
        Clock::time_point hold_deadline{}, keepalive_at{};
        std::chrono::seconds hold{0};
        std::uint32_t remote_id = 0;
        Session session;
        Capabilities caps;  // of the peer
    };

    struct Peer {
        PeerConfig cfg;
        Conn* conn = nullptr;  // the connection that is established
        Clock::time_point next_connect{};
        std::map<Prefix, Attributes> adj_in, adj_out;
        Capabilities caps;     // what both sides agreed on
        Session session;
        std::uint32_t remote_id = 0;
    };

    Config cfg;
    int listen_fd = -1;
    std::uint16_t bound_port = 0;
    int wake[2] = {-1, -1};
    std::vector<std::unique_ptr<Conn>> conns;
    std::vector<Peer> peers;
    std::map<Prefix, Attributes> local;  // this speaker's own routes
    std::map<Prefix, Route> rib;         // Loc-RIB
    std::vector<Event> log;
    Stats st;
    std::string error;
    mutable std::mutex mu;
    std::thread th;
    std::atomic<bool> running{false};

    explicit Impl(Config c) : cfg(std::move(c)) {
        for (auto& p : cfg.peers) {
            Peer x;
            x.cfg = p;
            peers.push_back(std::move(x));
        }
        if (::pipe2(wake, O_NONBLOCK | O_CLOEXEC) != 0) wake[0] = wake[1] = -1;
    }

    ~Impl() {
        for (auto& c : conns) ::close(c->fd);
        if (listen_fd >= 0) ::close(listen_fd);
        if (wake[0] >= 0) ::close(wake[0]), ::close(wake[1]);
    }

    void note(const std::string& peer, std::string what, std::uint8_t code = 0, std::uint8_t sub = 0, std::string text = {}) {
        if (cfg.verbose) {
            std::fprintf(stderr, "[AS%u %s] %s %u/%u %s\n", cfg.as, peer.c_str(), what.c_str(), code, sub, text.c_str());
        }
        log.push_back(Event{peer, std::move(what), code, sub, std::move(text)});
        if (log.size() > 10000) log.erase(log.begin(), log.begin() + 5000);
    }

    std::string name_of(const Conn& c) const {
        return c.peer >= 0 ? peers[c.peer].cfg.name : "port?";
    }

    void poke() {
        if (wake[1] >= 0) {
            char b = 1;
            [[maybe_unused]] auto r = ::write(wake[1], &b, 1);
        }
    }

    // --- sending ---

    void send(Conn& c, const Bytes& b) {
        c.out.insert(c.out.end(), b.begin(), b.end());
        flush(c);
    }

    void flush(Conn& c) {
        while (!c.out.empty()) {
            ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
            if (n > 0) {
                c.out.erase(c.out.begin(), c.out.begin() + n);
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            c.out.clear();
            c.closing = true;  // the peer is gone
            return;
        }
    }

    void notify(Conn& c, std::uint8_t code, std::uint8_t sub, Bytes data, const std::string& text) {
        if (c.state != State::connect) {
            send(c, encode_notification(Notification{code, sub, data}));
        }
        note(name_of(c), "sent NOTIFICATION", code, sub, text);
        drop(c);
    }

    // stop using a connection; it is closed once what is left to write is written
    void drop(Conn& c) {
        if (c.peer >= 0 && peers[c.peer].conn == &c) {
            Peer& p = peers[c.peer];
            p.conn = nullptr;
            p.adj_out.clear();
            std::vector<Prefix> gone;
            for (auto& [pf, a] : p.adj_in) gone.push_back(pf);
            p.adj_in.clear();
            note(p.cfg.name, "closed");
            decide(gone);
        }
        if (c.peer >= 0) peers[c.peer].next_connect = Clock::now() + cfg.connect_retry;
        c.state = State::idle;
        c.closing = true;
        c.close_by = Clock::now() + std::chrono::seconds(1);
    }

    // --- the loop ---

    void connect_peers(Clock::time_point now) {
        for (std::size_t i = 0; i < peers.size(); i++) {
            Peer& p = peers[i];
            if (p.cfg.passive || p.cfg.port == 0 || p.conn || now < p.next_connect) continue;
            bool pending = false;
            for (auto& c : conns)
                if (c->outgoing && c->peer == int(i) && c->state != State::idle) pending = true;
            if (pending) continue;
            p.next_connect = now + cfg.connect_retry;
            int fd = loopback_socket();
            if (fd < 0) continue;
            auto a = loopback(p.cfg.port);
            int r = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
            if (r != 0 && errno != EINPROGRESS) {
                ::close(fd);
                continue;
            }
            auto c = std::make_unique<Conn>();
            c->fd = fd;
            c->outgoing = true;
            c->peer = int(i);
            c->state = State::connect;
            c->hold_deadline = now + std::chrono::seconds(10);  // the connection must come up by then
            conns.push_back(std::move(c));
        }
    }

    void send_open(Conn& c) {
        Open o;
        o.my_as = cfg.as > 0xffff ? as_trans : std::uint16_t(cfg.as);
        o.hold = cfg.hold;
        o.id = cfg.id;
        o.caps.ipv4_unicast = true;
        o.caps.ipv6_unicast = cfg.ipv6;
        o.caps.route_refresh = cfg.route_refresh;
        if (cfg.four_octet_as) o.caps.four_octet_as = cfg.as;
        send(c, encode_open(o));
        c.state = State::open_sent;
        c.hold_deadline = Clock::now() + std::chrono::minutes(4);  // a large value in OpenSent (RFC 4271 8.2.2)
    }

    void accept_all() {
        for (;;) {
            int fd = ::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) return;
            int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            auto c = std::make_unique<Conn>();
            c->fd = fd;
            send_open(*c);
            conns.push_back(std::move(c));
        }
    }

    void loop_once(int timeout_ms) {
        std::vector<pollfd> fds;
        std::vector<Conn*> who;
        {
            std::lock_guard lk(mu);
            auto now = Clock::now();
            connect_peers(now);
            timers(now);
            reap(now);
            fds.push_back(pollfd{wake[0], POLLIN, 0});
            who.push_back(nullptr);
            if (listen_fd >= 0) {
                fds.push_back(pollfd{listen_fd, POLLIN, 0});
                who.push_back(nullptr);
            }
            for (auto& c : conns) {
                short ev = 0;
                if (c->state == State::connect && c->outgoing) ev = POLLOUT;
                else {
                    if (!c->closing) ev |= POLLIN;
                    if (!c->out.empty()) ev |= POLLOUT;
                }
                fds.push_back(pollfd{c->fd, ev, 0});
                who.push_back(c.get());
            }
        }
        ::poll(fds.data(), fds.size(), timeout_ms);
        std::lock_guard lk(mu);
        char buf[65536];
        if (fds[0].revents) while (::read(wake[0], buf, sizeof buf) > 0) {}
        std::size_t k = 1;
        if (listen_fd >= 0) {
            if (fds[1].revents & POLLIN) accept_all();
            k = 2;
        }
        for (; k < fds.size(); k++) {
            Conn* c = who[k];
            short re = fds[k].revents;
            if (!re) continue;
            if (c->state == State::connect && c->outgoing) {
                int err = 0;
                socklen_t len = sizeof err;
                ::getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &len);
                if (err != 0 || (re & (POLLERR | POLLHUP))) {
                    c->state = State::idle;
                    c->closing = true;
                    continue;
                }
                send_open(*c);
                continue;
            }
            if (re & POLLOUT) flush(*c);
            if (re & (POLLIN | POLLHUP | POLLERR)) {
                if (!c->closing) receive(*c, buf, sizeof buf);
            }
        }
    }

    void receive(Conn& c, char* buf, std::size_t cap) {
        // the messages that came before the end of the connection are handled first: a NOTIFICATION is
        // often followed at once by the end (RFC 4271 6: the sender closes the connection after it)
        bool ended = false, failed = false;
        for (;;) {
            ssize_t n = ::recv(c.fd, buf, cap, 0);
            if (n > 0) {
                c.in.insert(c.in.end(), buf, buf + n);
                continue;
            }
            if (n == 0) {
                ended = true;
                break;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            failed = true;
            break;
        }
        handle_input(c);
        if ((ended || failed) && !c.closing) {
            if (ended) note(name_of(c), "connection closed by the peer");
            drop(c);
        }
    }

    void handle_input(Conn& c) {
        std::size_t used = 0;
        while (!c.closing) {
            Frame f = frame(c.in.data() + used, c.in.size() - used);
            if (f.error) {
                notify(c, f.error->code, f.error->subcode, f.error->data, f.error->text);
                return;
            }
            if (!f.length) break;
            message(c, c.in.data() + used, *f.length);
            used += *f.length;
        }
        c.in.erase(c.in.begin(), c.in.begin() + std::min(used, c.in.size()));
    }

    void message(Conn& c, const std::uint8_t* p, std::size_t n) {
        Decoded d = decode(p, n, c.session);
        if (d.error) {
            if (c.state == State::established) note(name_of(c), "update error", d.error->code, d.error->subcode, d.error->text);
            notify(c, d.error->code, d.error->subcode, d.error->data, d.error->text);
            return;
        }
        Message& m = *d.msg;
        auto now = Clock::now();
        if (m.type == Type::notification) {
            note(name_of(c), "received NOTIFICATION", m.notification.code, m.notification.subcode, hex(m.notification.data.data(), m.notification.data.size()));
            drop(c);
            return;
        }
        switch (c.state) {
            case State::open_sent:
                if (m.type != Type::open) return notify(c, 5, 1, {}, "not an OPEN in OpenSent");  // RFC 6608
                return opened(c, m.open);
            case State::open_confirm:
                if (m.type == Type::keepalive) return established(c);
                return notify(c, 5, 2, {}, "not a KEEPALIVE in OpenConfirm");
            case State::established:
                if (c.hold.count()) c.hold_deadline = now + c.hold;
                if (m.type == Type::keepalive) return;
                if (m.type == Type::update) return update(c, m);
                if (m.type == Type::route_refresh) return refreshed(c, m.route_refresh);
                return notify(c, 5, 3, {}, "an OPEN in Established");
            default:
                return;
        }
    }

    int peer_by_as(std::uint32_t as) const {
        for (std::size_t i = 0; i < peers.size(); i++)
            if (peers[i].cfg.as == as) return int(i);
        return -1;
    }

    void opened(Conn& c, const Open& o) {
        // a speaker without 4-octet AS numbers does not read the capability (RFC 6793 4.2.1)
        std::uint32_t as = cfg.four_octet_as && o.caps.four_octet_as ? *o.caps.four_octet_as : o.my_as;
        if (!o.unsupported_params.empty()) return notify(c, 2, 4, {}, "an optional parameter that is not a capability");
        if (o.hold == 1 || o.hold == 2) return notify(c, 2, 6, {}, "hold time");  // the .bgn refuses it already
        if (o.id == cfg.id) return notify(c, 2, 3, {}, "the same BGP identifier as ours");
        if (c.peer < 0) {
            c.peer = peer_by_as(as);
            if (c.peer < 0) return notify(c, 2, 2, {std::uint8_t(o.my_as >> 8), std::uint8_t(o.my_as)}, "no peer with AS " + std::to_string(as));
        }
        Peer& p = peers[c.peer];
        if (as != p.cfg.as) return notify(c, 2, 2, {std::uint8_t(o.my_as >> 8), std::uint8_t(o.my_as)}, "AS " + std::to_string(as) + ", expected " + std::to_string(p.cfg.as));
        c.remote_id = o.id;
        // collision (RFC 4271 6.8)
        for (auto& other : conns) {
            Conn& x = *other;
            if (&x == &c || x.peer != c.peer || x.closing) continue;
            if (x.state == State::established) return notify(c, 6, 7, {}, "collision with an established connection");
            if (x.state != State::open_confirm) continue;
            bool keep_remote = cfg.id < o.id;  // the higher identifier's connection stays
            Conn& loser = (x.outgoing == keep_remote) ? x : c;
            notify(loser, 6, 7, {}, "connection collision");
            if (&loser == &c) return;
        }
        c.hold = std::chrono::seconds(std::min(cfg.hold, o.hold));
        c.caps = o.caps;
        c.session.four_octet_as = cfg.four_octet_as && o.caps.four_octet_as.has_value();
        c.session.ebgp = as != cfg.as;
        send(c, encode_keepalive());
        c.state = State::open_confirm;
        auto now = Clock::now();
        c.hold_deadline = c.hold.count() ? now + c.hold : Clock::time_point::max();
        c.keepalive_at = c.hold.count() ? now + c.hold / 3 : Clock::time_point::max();
    }

    void established(Conn& c) {
        Peer& p = peers[c.peer];
        for (auto& other : conns)
            if (other.get() != &c && other->peer == c.peer && !other->closing && other->state != State::idle)
                notify(*other, 6, 7, {}, "connection collision");
        c.state = State::established;
        p.conn = &c;
        p.remote_id = c.remote_id;
        p.session = c.session;
        p.caps.ipv4_unicast = c.caps.ipv4_unicast;
        p.caps.ipv6_unicast = cfg.ipv6 && c.caps.ipv6_unicast;
        p.caps.route_refresh = cfg.route_refresh && c.caps.route_refresh;
        p.caps.four_octet_as = c.session.four_octet_as ? c.caps.four_octet_as : std::nullopt;
        p.adj_in.clear();
        p.adj_out.clear();
        note(p.cfg.name, "established", 0, 0, c.session.four_octet_as ? "4-octet AS" : "2-octet AS");
        std::vector<Prefix> all;
        for (auto& [pf, r] : rib) all.push_back(pf);
        advertise(c.peer, all);
    }

    void timers(Clock::time_point now) {
        for (auto& cp : conns) {
            Conn& c = *cp;
            if (c.closing) continue;
            if (now >= c.hold_deadline) {
                if (c.state == State::connect) {
                    drop(c);
                    continue;
                }
                notify(c, 4, 0, {}, "hold timer expired");
                continue;
            }
            if ((c.state == State::open_confirm || c.state == State::established) && now >= c.keepalive_at) {
                send(c, encode_keepalive());
                c.keepalive_at = now + c.hold / 3;
            }
        }
    }

    void reap(Clock::time_point now) {
        std::erase_if(conns, [&](const std::unique_ptr<Conn>& c) {
            if (!c->closing || (!c->out.empty() && now < c->close_by)) return false;
            ::close(c->fd);
            return true;
        });
    }

    // --- routes ---

    bool family(const Peer& p, const Prefix& pf) const {
        return pf.afi == Afi::ipv4 ? p.caps.ipv4_unicast : p.caps.ipv6_unicast;
    }

    void update(Conn& c, const Message& m) {
        Peer& p = peers[c.peer];
        st.updates_received++;
        Action worst = Action::none;
        for (auto& e : m.errors) {
            worst = std::max(worst, e.action);
            note(p.cfg.name, e.action == Action::treat_as_withdraw ? "treat-as-withdraw" : "attribute discard", e.code, e.subcode, e.text);
        }
        std::vector<Prefix> changed;
        for (auto& pf : m.update.withdrawn) {
            if (p.adj_in.erase(pf)) changed.push_back(pf);
        }
        for (auto& pf : m.update.nlri) {
            st.prefixes_received++;
            bool loop = m.update.attrs.path_has(cfg.as);  // RFC 4271 9.1.2
            if (worst == Action::treat_as_withdraw || loop || !family(p, pf)) {
                if (p.adj_in.erase(pf)) changed.push_back(pf);
                continue;
            }
            p.adj_in[pf] = m.update.attrs;
            changed.push_back(pf);
        }
        decide(changed);
    }

    void refreshed(Conn& c, const RouteRefresh& r) {
        Peer& p = peers[c.peer];
        if (!p.caps.route_refresh) return;  // not agreed: ignored
        std::vector<Prefix> all;
        for (auto& [pf, a] : p.adj_out)
            if (pf.afi == r.afi) all.push_back(pf);
        // send them again as they are
        for (auto& pf : all) p.adj_out.erase(pf);
        advertise(c.peer, all);
        note(p.cfg.name, "route refresh answered", 0, 0, std::to_string(all.size()) + " prefixes");
    }

    // RFC 4271 9.1.2, the simplest form: LOCAL_PREF, own routes, AS_PATH length, ORIGIN, MED (same neighbor AS),
    // eBGP over iBGP, the lower BGP identifier
    static bool better(const Route& a, const Route& b) {
        auto lp = [](const Route& r) { return r.attrs.local_pref.value_or(default_local_pref); };
        if (lp(a) != lp(b)) return lp(a) > lp(b);
        if ((a.peer < 0) != (b.peer < 0)) return a.peer < 0;
        if (a.attrs.path_length() != b.attrs.path_length()) return a.attrs.path_length() < b.attrs.path_length();
        if (a.attrs.origin != b.attrs.origin) return a.attrs.origin < b.attrs.origin;
        auto first = [](const Route& r) { return r.attrs.as_path.empty() || r.attrs.as_path[0].as.empty() ? 0u : r.attrs.as_path[0].as[0]; };
        if (first(a) == first(b) && a.attrs.med.value_or(0) != b.attrs.med.value_or(0)) return a.attrs.med.value_or(0) < b.attrs.med.value_or(0);
        if (a.ebgp != b.ebgp) return a.ebgp;
        return a.peer_id < b.peer_id;
    }

    void decide(const std::vector<Prefix>& prefixes) {
        std::vector<Prefix> changed;
        for (auto& pf : prefixes) {
            std::optional<Route> best;
            if (auto it = local.find(pf); it != local.end()) best = Route{pf, it->second, -1, cfg.id, false};
            for (std::size_t i = 0; i < peers.size(); i++) {
                auto it = peers[i].adj_in.find(pf);
                if (it == peers[i].adj_in.end()) continue;
                Route r{pf, it->second, int(i), peers[i].remote_id, peers[i].session.ebgp};
                if (!best || better(r, *best)) best = std::move(r);
            }
            auto cur = rib.find(pf);
            if (!best) {
                if (cur != rib.end()) {
                    rib.erase(cur);
                    changed.push_back(pf);
                }
                continue;
            }
            if (cur != rib.end() && cur->second.peer == best->peer && cur->second.attrs == best->attrs) continue;
            rib[pf] = std::move(*best);
            changed.push_back(pf);
        }
        if (changed.empty()) return;
        for (std::size_t i = 0; i < peers.size(); i++)
            if (peers[i].conn) advertise(int(i), changed);
    }

    // the attributes that go to a peer (RFC 4271 5.1), or nothing
    std::optional<Attributes> exported(const Route& r, const Peer& to, int to_index) const {
        if (r.peer == to_index) return std::nullopt;
        bool from_ibgp = r.peer >= 0 && !peers[r.peer].session.ebgp;
        if (from_ibgp && !to.session.ebgp) return std::nullopt;  // iBGP routes are not passed to iBGP peers
        Attributes a = r.attrs;
        if (to.session.ebgp) {
            if (a.as_path.empty() || a.as_path[0].type != SegmentType::as_sequence || a.as_path[0].as.size() >= 255) {
                a.as_path.insert(a.as_path.begin(), Segment{SegmentType::as_sequence, {}});
            }
            a.as_path[0].as.insert(a.as_path[0].as.begin(), cfg.as);
            a.local_pref.reset();
            if (r.peer >= 0) a.med.reset();  // a MED is not passed to another AS (RFC 4271 5.1.4)
            a.next_hop = cfg.next_hop;
            a.next_hop6 = cfg.next_hop6;
        }
        else {
            if (!a.local_pref) a.local_pref = default_local_pref;
            if (r.peer < 0) {
                a.next_hop = cfg.next_hop;
                a.next_hop6 = cfg.next_hop6;
            }
        }
        return a;
    }

    void advertise(int to_index, const std::vector<Prefix>& prefixes) {
        Peer& to = peers[to_index];
        if (!to.conn) return;
        std::vector<Prefix> withdrawn;
        std::vector<std::pair<Attributes, std::vector<Prefix>>> groups;
        for (auto& pf : prefixes) {
            if (!family(to, pf)) continue;
            auto it = rib.find(pf);
            std::optional<Attributes> a;
            if (it != rib.end()) a = exported(it->second, to, to_index);
            auto out = to.adj_out.find(pf);
            if (!a) {
                if (out != to.adj_out.end()) {
                    to.adj_out.erase(out);
                    withdrawn.push_back(pf);
                }
                continue;
            }
            if (out != to.adj_out.end() && out->second == *a) continue;
            to.adj_out[pf] = *a;
            auto g = std::find_if(groups.begin(), groups.end(), [&](auto& x) { return x.first == *a; });
            if (g == groups.end()) groups.emplace_back(*a, std::vector<Prefix>{pf});
            else g->second.push_back(pf);
        }
        Session s = to.session;
        if (!withdrawn.empty()) {
            for (auto& b : encode_updates(withdrawn, {}, Attributes{}, s)) {
                send(*to.conn, b);
                st.updates_sent++;
            }
        }
        for (auto& [a, list] : groups) {
            for (auto& b : encode_updates({}, list, a, s)) {
                send(*to.conn, b);
                st.updates_sent++;
            }
        }
    }
};

// --- the interface ---

Speaker::Speaker(Config c) : impl(std::make_unique<Impl>(std::move(c))) {}

Speaker::~Speaker() {
    stop();
}

bool Speaker::listen() {
    std::lock_guard lk(impl->mu);
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    auto a = loopback(impl->cfg.listen_port);
    if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd, 16) != 0) {
        impl->error = std::string("listen: ") + std::strerror(errno);
        if (fd >= 0) ::close(fd);
        return false;
    }
    socklen_t len = sizeof a;
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    impl->listen_fd = fd;
    impl->bound_port = ntohs(a.sin_port);
    return true;
}

std::uint16_t Speaker::port() const {
    std::lock_guard lk(impl->mu);
    return impl->bound_port;
}

void Speaker::set_peer_port(const std::string& name, std::uint16_t port) {
    std::lock_guard lk(impl->mu);
    for (auto& p : impl->peers)
        if (p.cfg.name == name) p.cfg.port = port;
}

void Speaker::start() {
    impl->running = true;
    impl->th = std::thread([this] {
        while (impl->running) impl->loop_once(50);
    });
}

void Speaker::stop() {
    if (!impl->running) return;
    impl->running = false;
    impl->poke();
    if (impl->th.joinable()) impl->th.join();
}

void Speaker::announce(const Prefix& p, Attributes extra) {
    announce(std::vector<Prefix>{p}, std::move(extra));
}

void Speaker::withdraw(const Prefix& p) {
    withdraw(std::vector<Prefix>{p});
}

void Speaker::announce(const std::vector<Prefix>& ps, Attributes extra) {
    std::lock_guard lk(impl->mu);
    extra.next_hop = impl->cfg.next_hop;
    extra.next_hop6 = impl->cfg.next_hop6;
    for (auto& p : ps) impl->local[p] = extra;
    impl->decide(ps);
    impl->poke();
}

void Speaker::withdraw(const std::vector<Prefix>& ps) {
    std::lock_guard lk(impl->mu);
    for (auto& p : ps) impl->local.erase(p);
    impl->decide(ps);
    impl->poke();
}

bool Speaker::request_refresh(const std::string& peer, Afi afi) {
    std::lock_guard lk(impl->mu);
    for (auto& p : impl->peers) {
        if (p.cfg.name != peer || !p.conn || !p.caps.route_refresh) continue;
        impl->send(*p.conn, encode_route_refresh(RouteRefresh{afi, safi_unicast}));
        return true;
    }
    return false;
}

void Speaker::close_peer(const std::string& peer) {
    std::lock_guard lk(impl->mu);
    for (auto& p : impl->peers) {
        if (p.cfg.name == peer) {
            p.cfg.passive = true;  // no new connection
            if (p.conn) impl->notify(*p.conn, 6, 2, {}, "administrative shutdown");
        }
    }
    impl->poke();
}

State Speaker::state(const std::string& peer) const {
    std::lock_guard lk(impl->mu);
    State best = State::idle;
    for (std::size_t i = 0; i < impl->peers.size(); i++) {
        if (impl->peers[i].cfg.name != peer) continue;
        for (auto& c : impl->conns)
            if (c->peer == int(i) && !c->closing && c->state > best) best = c->state;
    }
    return best;
}

std::map<Prefix, Route> Speaker::loc_rib() const {
    std::lock_guard lk(impl->mu);
    return impl->rib;
}

std::map<Prefix, Attributes> Speaker::adj_rib_in(const std::string& peer) const {
    std::lock_guard lk(impl->mu);
    for (auto& p : impl->peers)
        if (p.cfg.name == peer) return p.adj_in;
    return {};
}

std::vector<Event> Speaker::events() const {
    std::lock_guard lk(impl->mu);
    return impl->log;
}

Stats Speaker::stats() const {
    std::lock_guard lk(impl->mu);
    return impl->st;
}

std::string Speaker::last_error() const {
    std::lock_guard lk(impl->mu);
    return impl->error;
}

std::string Speaker::show() const {
    std::lock_guard lk(impl->mu);
    std::ostringstream o;
    o << "AS " << impl->cfg.as << " id " << impl->cfg.id << " port " << impl->bound_port << "\n";
    for (std::size_t i = 0; i < impl->peers.size(); i++) {
        auto& p = impl->peers[i];
        State s = State::idle;
        for (auto& c : impl->conns)
            if (c->peer == int(i) && !c->closing && c->state > s) s = c->state;
        o << "peer " << p.cfg.name << " AS " << p.cfg.as << " " << state_name(s) << " in " << p.adj_in.size() << " out " << p.adj_out.size() << "\n";
    }
    for (auto& [pf, r] : impl->rib) {
        o << pf.str() << " path [" << r.attrs.path_str() << "] from " << (r.peer < 0 ? "self" : impl->peers[r.peer].cfg.name) << "\n";
    }
    return o.str();
}

}  // namespace bgp
