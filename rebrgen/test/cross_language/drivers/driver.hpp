// Driver of the cross language test for ebm2cpp. See ../README.md for the protocol.
// run.py includes this file before the generated dump_members functions.
#pragma once
#include <array>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace cross {
    template <class T>
    concept HasMembers = requires(const T& t, std::string& out) { dump_members(t, out); };

    template <class T>
    struct is_variant : std::false_type {};
    template <class... T>
    struct is_variant<std::variant<T...>> : std::true_type {};

    inline void hex(std::string& out, std::uint64_t v, int digits) {
        for (int i = digits - 1; i >= 0; i--) {
            out += "0123456789abcdef"[(v >> (i * 4)) & 15];
        }
    }

    template <class T>
    void dump(const T& v, std::string& out) {
        if constexpr (std::is_enum_v<T>) {
            dump(static_cast<std::underlying_type_t<T>>(v), out);
        }
        else if constexpr (std::is_same_v<T, bool>) {
            out += v ? "1" : "0";
        }
        else if constexpr (std::is_integral_v<T>) {
            out += std::to_string(v);
        }
        else if constexpr (std::is_floating_point_v<T>) {
            if (v != v) {
                out += "\"f:nan\"";
                return;
            }
            out += "\"f:";
            hex(out, std::bit_cast<std::uint64_t>(double(v)), 16);
            out += "\"";
        }
        else if constexpr (HasMembers<T>) {
            out += "{";
            dump_members(v, out);
            if (out.back() == ',') {
                out.pop_back();
            }
            out += "}";
        }
        else if constexpr (requires { v.begin(); v.end(); }) {
            out += "[";
            for (const auto& x : v) {
                if constexpr (std::is_same_v<std::remove_cvref_t<decltype(x)>, char>) {
                    dump(std::uint8_t(x), out);
                }
                else {
                    dump(x, out);
                }
                out += ",";
            }
            if (out.back() == ',') {
                out.pop_back();
            }
            out += "]";
        }
        else if constexpr (requires { bool(v); *v; }) {
            if (!v) {  // an element that a decode that failed did not reach
                out += "null";
                return;
            }
            dump(*v, out);
        }
        else {
            out += "\"unknown\"";
        }
    }

    // adds "name:value," ; the members of an anonymous struct or union go into the parent
    template <class T>
    void member(const char* name, bool anonymous, const T& v, std::string& out) {
        if constexpr (is_variant<T>::value) {
            std::visit([&](const auto& x) {
                if constexpr (!std::is_same_v<std::remove_cvref_t<decltype(x)>, std::monostate>) {
                    member(name, anonymous, x, out);
                }
            },
                       v);
        }
        else if constexpr (HasMembers<T>) {
            if (anonymous) {
                dump_members(v, out);
                return;
            }
            out = out + "\"" + name + "\":";
            dump(v, out);
            out += ",";
        }
        else {
            if constexpr (!std::is_arithmetic_v<T> && requires { bool(v); *v; }) {
                if (!v) {
                    return;
                }
                member(name, anonymous, *v, out);
                return;
            }
            out = out + "\"" + name + "\":";
            dump(v, out);
            out += ",";
        }
    }

    inline std::string escape(const std::string& s) {
        std::string out;
        for (char c : s) {
            if (c == '"' || c == '\\') {
                out += '\\';
            }
            out += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
        }
        return out;
    }

    template <class T>
    std::string run(const std::vector<std::uint8_t>& data) {
        auto failed = [](const char* phase, bool crash, const std::string& e) {
            return std::string("\"s\":\"") + phase + "\",\"c\":" + (crash ? "true" : "false") + ",\"e\":\"" + escape(e) + "\"";
        };
        std::string head;
        const char* phase = "decode";
        try {
            // --reuse: one object for all inputs of a format
            static std::unique_ptr<T> target;
            static const bool reuse = std::getenv("EBM_CROSS_REUSE") != nullptr;
            if (!target || !reuse) {
                target = std::make_unique<T>();
            }
            ::futils::binary::reader r{::futils::view::rvec(data.data(), data.size())};
            if (auto err = target->decode(r)) {
                return failed(phase, false, err.template error<std::string>());
            }
            head = "\"n\":" + std::to_string(r.offset()) + ",\"v\":";
            dump(*target, head);
            head += ",";
            phase = "encode";
            std::vector<std::uint8_t> buf(std::size_t(1) << 20);
            ::futils::binary::writer w{::futils::view::wvec(buf.data(), buf.size())};
            if (auto err = target->encode(w)) {
                return head + failed(phase, false, err.template error<std::string>());
            }
            head += "\"s\":\"ok\",\"o\":\"";
            for (std::size_t i = 0; i < w.offset(); i++) {
                hex(head, buf[i], 2);
            }
            return head + "\"";
        } catch (const std::exception& e) {
            return head + failed(phase, true, std::string("exception: ") + e.what());
        }
    }

    using Run = std::string (*)(const std::vector<std::uint8_t>&);

    inline int main(int argc, char** argv, Run (*find)(const std::string&)) {
        if (argc < 3) {
            return 1;
        }
        std::ifstream f(argv[1]);
        std::size_t start = std::stoull(argv[2]);
        std::string line;
        for (std::size_t i = 0; std::getline(f, line); i++) {
            if (i < start) {
                continue;
            }
            auto tab = line.find('\t');
            std::vector<std::uint8_t> data;
            for (std::size_t p = tab + 1; p + 1 < line.size(); p += 2) {
                std::uint8_t b = 0;
                std::from_chars(line.data() + p, line.data() + p + 2, b, 16);
                data.push_back(b);
            }
            // no spare capacity: the sanitizer sees a read that goes past the end
            data.shrink_to_fit();
            std::cout << "{\"i\":" << i << "," << find(line.substr(0, tab))(data) << "}" << std::endl;
        }
        return 0;
    }
}  // namespace cross
