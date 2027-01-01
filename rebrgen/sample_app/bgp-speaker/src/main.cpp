// bgp-speaker: a BGP-4 speaker on 127.0.0.1, with commands on the standard input.
#include <arpa/inet.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>

#include "speaker.hpp"

using namespace bgp;

static void usage() {
    std::fprintf(stderr,
                 "usage: bgp-speaker --as AS --id A.B.C.D [--port PORT] [--hold SECONDS] [--no-ipv6] [--two-octet-as]\n"
                 "                   [--peer NAME:PORT:AS[:passive]]... [--announce PREFIX]... [--verbose]\n"
                 "commands (standard input): announce PREFIX | withdraw PREFIX | refresh PEER [ipv4|ipv6] | close PEER | show | quit\n");
}

static volatile std::sig_atomic_t stop_now = 0;

int main(int argc, char** argv) {
    Config c;
    std::vector<Prefix> announce;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--as") c.as = std::uint32_t(std::stoul(value()));
        else if (a == "--id") {
            in_addr x{};
            if (inet_pton(AF_INET, value().c_str(), &x) != 1) return usage(), 2;
            c.id = ntohl(x.s_addr);
        }
        else if (a == "--port") c.listen_port = std::uint16_t(std::stoul(value()));
        else if (a == "--hold") c.hold = std::uint16_t(std::stoul(value()));
        else if (a == "--no-ipv6") c.ipv6 = false;
        else if (a == "--two-octet-as") c.four_octet_as = false;
        else if (a == "--verbose") c.verbose = true;
        else if (a == "--peer") {
            std::stringstream ss(value());
            std::string name, port, as, mode;
            std::getline(ss, name, ':');
            std::getline(ss, port, ':');
            std::getline(ss, as, ':');
            std::getline(ss, mode, ':');
            if (name.empty() || port.empty() || as.empty()) return usage(), 2;
            c.peers.push_back(PeerConfig{name, std::uint16_t(std::stoul(port)), std::uint32_t(std::stoul(as)), mode == "passive"});
        }
        else if (a == "--announce") {
            auto p = Prefix::parse(value());
            if (!p) return usage(), 2;
            announce.push_back(*p);
        }
        else return usage(), 2;
    }
    if (c.as == 0 || c.id == 0 || (c.hold != 0 && c.hold < 3)) return usage(), 2;
    Speaker s(c);
    if (!s.listen()) {
        std::fprintf(stderr, "bgp-speaker: %s\n", s.last_error().c_str());
        return 1;
    }
    std::printf("listening on 127.0.0.1:%u\n", s.port());
    std::fflush(stdout);
    s.announce(announce);
    s.start();
    // without SA_RESTART, so that a signal ends the read of a command
    struct sigaction sa {};
    sa.sa_handler = [](int) { stop_now = 1; };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::string line;
    while (!stop_now && std::getline(std::cin, line)) {
        std::stringstream ss(line);
        std::string cmd, arg, arg2;
        ss >> cmd >> arg >> arg2;
        if (cmd == "quit") break;
        if (cmd == "show") std::cout << s.show() << std::flush;
        else if (cmd == "announce" || cmd == "withdraw") {
            auto p = Prefix::parse(arg);
            if (!p) {
                std::cout << "not a prefix: " << arg << std::endl;
                continue;
            }
            if (cmd == "announce") s.announce(*p);
            else s.withdraw(*p);
        }
        else if (cmd == "refresh") {
            if (!s.request_refresh(arg, arg2 == "ipv6" ? Afi::ipv6 : Afi::ipv4)) std::cout << "no route refresh with " << arg << std::endl;
        }
        else if (cmd == "close") s.close_peer(arg);
        else if (!cmd.empty()) std::cout << "unknown command: " << cmd << std::endl;
    }
    // standard input closed: keep running until a signal, so that the speaker can run in the background
    while (!stop_now && std::cin.eof()) pause();
    s.stop();
    return 0;
}
