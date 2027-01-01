// A BGP-4 speaker on 127.0.0.1: sessions (RFC 4271 8), the RIBs and the simplest best path (9.1).
// One thread runs the loop (poll); the public functions may be called from other threads.
#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "wire.hpp"

namespace bgp {

using Clock = std::chrono::steady_clock;

struct PeerConfig {
    std::string name;
    std::uint16_t port = 0;  // where the peer listens on 127.0.0.1
    std::uint32_t as = 0;
    bool passive = false;    // wait for the peer to connect
};

struct Config {
    std::uint32_t as = 0;
    std::uint32_t id = 0;                        // BGP identifier
    std::uint16_t listen_port = 0;               // 0: a free port
    std::uint16_t hold = 90;                     // seconds; 0 or >= 3 (RFC 4271 4.2)
    std::chrono::milliseconds connect_retry{1000};
    bool ipv6 = true;                            // the multiprotocol capability for IPv6 unicast
    bool four_octet_as = true;                   // RFC 6793
    bool route_refresh = true;                   // RFC 2918
    std::array<std::uint8_t, 4> next_hop{127, 0, 0, 1};
    std::array<std::uint8_t, 16> next_hop6{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    std::vector<PeerConfig> peers;
    bool verbose = false;                        // log to stderr
};

enum class State { idle, connect, open_sent, open_confirm, established };
const char* state_name(State s);

struct Route {
    Prefix prefix;
    Attributes attrs;
    int peer = -1;  // -1: this speaker's own route
    std::uint32_t peer_id = 0;
    bool ebgp = false;
};

// what happened, for tests and for the log
struct Event {
    std::string peer;
    std::string what;  // "sent NOTIFICATION", "received NOTIFICATION", "established", "closed", "update error"
    std::uint8_t code = 0, subcode = 0;
    std::string text;
};

struct Stats {
    std::uint64_t updates_received = 0, updates_sent = 0, prefixes_received = 0;
};

class Speaker {
   public:
    explicit Speaker(Config c);
    ~Speaker();
    Speaker(const Speaker&) = delete;
    Speaker& operator=(const Speaker&) = delete;

    bool listen();                 // bind and listen; false on an error (see last_error())
    std::uint16_t port() const;    // the listening port
    void start();                  // the loop in a thread of its own
    void stop();
    void set_peer_port(const std::string& name, std::uint16_t port);  // before start, for peers on free ports

    void announce(const Prefix& p, Attributes extra = {});
    void withdraw(const Prefix& p);
    void announce(const std::vector<Prefix>& ps, Attributes extra = {});  // in as few UPDATEs as fit
    void withdraw(const std::vector<Prefix>& ps);
    bool request_refresh(const std::string& peer, Afi afi);  // false: the peer did not agree to route refresh
    void close_peer(const std::string& peer);               // Cease, administrative shutdown (RFC 4486 4)

    State state(const std::string& peer) const;
    std::map<Prefix, Route> loc_rib() const;
    std::map<Prefix, Attributes> adj_rib_in(const std::string& peer) const;
    std::vector<Event> events() const;
    Stats stats() const;
    std::string last_error() const;
    std::string show() const;  // the peers and the Loc-RIB as text

   private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

}  // namespace bgp
