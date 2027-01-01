// The time and the memory for many routes: speaker a announces N IPv4 /24 routes to speaker b (eBGP, 127.0.0.1),
// then withdraws them. Both speakers are in this one process, so the memory is that of the two.
// Usage: bench [N]   (default 100000)
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include "../src/speaker.hpp"

using namespace bgp;
using namespace std::chrono_literals;

static long status_kb(const char* key) {
    std::ifstream f("/proc/self/status");
    std::string k;
    long v = 0;
    while (f >> k) {
        if (k == key) {
            f >> v;
            return v;
        }
        f.ignore(1 << 20, '\n');
    }
    return -1;
}

static double since(Clock::time_point t) {
    return std::chrono::duration<double>(Clock::now() - t).count();
}

int main(int argc, char** argv) {
    int n = argc > 1 ? std::atoi(argv[1]) : 100000;
    Config ca, cb;
    ca.as = 65001, ca.id = 1, ca.connect_retry = 100ms;
    cb.as = 65002, cb.id = 2, cb.connect_retry = 100ms;
    ca.peers = {{"b", 0, 65002}};
    cb.peers = {{"a", 0, 65001, true}};
    Speaker a(ca), b(cb);
    if (!a.listen() || !b.listen()) return 1;
    a.set_peer_port("b", b.port());
    a.start();
    b.start();
    auto t0 = Clock::now();
    while (b.state("a") != State::established) {
        if (since(t0) > 10) return std::puts("no session"), 1;
        std::this_thread::sleep_for(10ms);
    }
    std::vector<Prefix> ps;
    for (int i = 0; i < n; i++) {
        Prefix p;
        p.len = 24;
        std::uint32_t x = 0x01000000u + (std::uint32_t(i) << 8);  // 1.0.0.0/24, 1.0.1.0/24, ...
        p.addr = {std::uint8_t(x >> 24), std::uint8_t(x >> 16), std::uint8_t(x >> 8), 0};
        ps.push_back(p);
    }
    long rss0 = status_kb("VmRSS:");
    auto t = Clock::now();
    a.announce(ps);
    double t_local = since(t);
    while (b.loc_rib().size() < std::size_t(n)) std::this_thread::sleep_for(5ms);
    double t_in = since(t);
    long rss1 = status_kb("VmRSS:");
    auto sa = a.stats(), sb = b.stats();
    t = Clock::now();
    a.withdraw(ps);
    while (!b.loc_rib().empty()) std::this_thread::sleep_for(5ms);
    double t_out = since(t);
    std::printf("routes %d\n", n);
    std::printf("announce: %.3f s in a, %.3f s until b has all (%llu UPDATEs sent, %llu received)\n", t_local, t_in,
                (unsigned long long)sa.updates_sent, (unsigned long long)sb.updates_received);
    std::printf("withdraw: %.3f s until b has none\n", t_out);
    std::printf("memory: VmRSS %ld kB before, %ld kB with the routes (+%ld kB for 2 speakers), VmHWM %ld kB\n", rss0, rss1,
                rss1 - rss0, status_kb("VmHWM:"));
    a.stop();
    b.stop();
    return 0;
}
