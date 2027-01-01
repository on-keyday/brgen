/*license*/
#pragma once
#include <algorithm>
#include <format>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// 出力する .ksy の形と、その綴り。木の事は知らない。
namespace brgen::nast::kaitai {

    // YAML の 1 つの値。そのまま書けない文字があれば引用符で囲む。
    inline std::string yaml_text(std::string_view s) {
        static const std::set<std::string_view> words{"true", "false", "null", "yes", "no", "on", "off", "y", "n", "~"};
        bool plain = !s.empty() && !words.contains(s) && s.back() != ' ' && s.back() != ':';
        for (std::size_t i = 0; plain && i < s.size(); i++) {
            const char c = s[i];
            const bool alnum = ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9') || c == '_' || c == '(';
            plain = alnum || (i > 0 && std::string_view(" .()+*/<>=-&|^%").contains(c));
        }
        if (plain) {
            return std::string(s);
        }
        std::string out = "'";
        for (auto c : s) {
            out += c;
            if (c == '\'') {
                out += c;
            }
        }
        return out + "'";
    }

    // seq か instances の 1 項目。
    struct Attr {
        std::string id;    // 無ければ名前の無い項目
        std::string orig;  // .bgn の名前
        std::vector<std::pair<std::string, std::string>> props;  // YAML の綴りのまま
        std::string condition;                                   // `if`
        std::vector<std::string> valid;                          // 全部が真
        bool repeated = false;
        bool can_check = false;       // valid を足してよい
        bool fixed = false;           // 読む位置を見る検査なので、動かせない
        std::vector<std::uint32_t> arms;  // 囲む腕

        // byte に揃えずに読む項目 (`b4`、`b12le`)
        bool is_bits() const {
            return std::ranges::any_of(props, [](auto& p) {
                return p.first == "type" && p.second.size() > 1 && p.second[0] == 'b' && p.second[1] >= '0' && p.second[1] <= '9' &&
                       p.second.find_first_not_of("0123456789", 1) >= std::min(p.second.size(), p.second.find("le", 1));
            });
        }

        Attr& set(std::string key, std::string value) {
            props.emplace_back(std::move(key), std::move(value));
            return *this;
        }
    };

    struct TypeDef {
        std::string id;
        std::string orig;
        std::vector<Attr> params;
        std::vector<Attr> seq;
        std::vector<Attr> instances;
    };

    struct EnumDef {
        std::string id;
        std::string orig;
        std::vector<std::pair<std::string, std::string>> members;  // 値と名前
    };

    struct Schema {
        std::string doc;
        TypeDef* root = nullptr;
        std::vector<TypeDef*> types;
        std::vector<EnumDef*> enums;
    };

    // 固定のバイト順は `u2{be}` の形で持ち、最後に決める: 1 種類しか無ければ meta に
    // 1 度だけ書く。
    inline constexpr std::string_view big_mark = "\x01";
    inline constexpr std::string_view little_mark = "\x02";
    // params の型。読む順は無いが、ksc は順の書いてない `u2` を断る
    inline constexpr std::string_view any_mark = "\x04";

    struct Writer {
        std::string out;

        void line(int depth, std::string_view text) {
            out.append(std::size_t(depth) * 2, ' ');
            out += text;
            out += '\n';
        }

        void body(const Attr& at, int depth, bool in_seq) {
            bool first = in_seq;
            auto put = [&](std::string_view key, std::string_view value) {
                line(first ? depth - 1 : depth, std::format("{}{}: {}", first ? "- " : "", key, value));
                first = false;
            };
            if (in_seq && !at.id.empty()) {
                put("id", yaml_text(at.id));
            }
            if (!at.orig.empty()) {
                put("-orig-id", yaml_text(at.orig));
            }
            for (auto& [k, v] : at.props) {
                put(k, v);
            }
            if (!at.condition.empty()) {
                put("if", yaml_text(at.condition));
            }
            if (!at.valid.empty()) {
                std::string all;
                for (auto& v : at.valid) {
                    const bool wrap = at.valid.size() > 1 && (v.contains(" or ") || v.starts_with("not "));
                    all += (all.empty() ? "" : " and ") + (wrap ? "(" + v + ")" : v);
                }
                put("valid", "");
                out.erase(out.size() - 2, 1);  // `valid:` の後ろの空白
                line(depth + 1, "expr: " + yaml_text(all));
            }
        }

        void type_body(const TypeDef& t, int depth) {
            if (!t.params.empty()) {
                line(depth, "params:");
                for (auto& at : t.params) {
                    body(at, depth + 2, true);
                }
            }
            line(depth, t.seq.empty() ? "seq: []" : "seq:");
            for (auto& at : t.seq) {
                body(at, depth + 2, true);
            }
            if (!t.instances.empty()) {
                line(depth, "instances:");
                for (auto& at : t.instances) {
                    line(depth + 1, yaml_text(at.id) + ":");
                    body(at, depth + 2, false);
                }
            }
        }

        std::string write(const Schema& s) {
            line(0, "meta:");
            line(1, "id: " + yaml_text(s.root->id));
            line(1, "\x03");
            if (!s.doc.empty()) {
                line(0, "doc: |");
                std::string_view rest = s.doc;
                while (!rest.empty()) {
                    auto n = rest.find('\n');
                    line(1, rest.substr(0, n));
                    rest = n == rest.npos ? "" : rest.substr(n + 1);
                }
            }
            line(0, "-orig-id: " + yaml_text(s.root->orig));
            type_body(*s.root, 0);
            if (!s.types.empty()) {
                line(0, "types:");
                for (auto* t : s.types) {
                    line(1, yaml_text(t->id) + ":");
                    if (!t->orig.empty()) {
                        line(2, "-orig-id: " + yaml_text(t->orig));
                    }
                    type_body(*t, 2);
                }
            }
            if (!s.enums.empty()) {
                line(0, "enums:");
                for (auto* e : s.enums) {
                    line(1, yaml_text(e->id) + ":");
                    for (auto& [value, name] : e->members) {
                        line(2, value + ": " + yaml_text(name));
                    }
                }
            }
            return resolve_order();
        }

        std::string resolve_order() {
            const bool big = out.contains(big_mark);
            const bool little = out.contains(little_mark);
            const bool one = big != little;
            std::string text;
            for (std::size_t i = 0; i < out.size(); i++) {
                const char c = out[i];
                if (c == big_mark[0] || c == little_mark[0]) {
                    text += one ? "" : c == big_mark[0] ? "be" : "le";
                }
                else if (c == any_mark[0]) {
                    text += one ? "" : "be";
                }
                else if (c == 3) {
                    if (one) {
                        text += big ? "endian: be" : "endian: le";
                    }
                    else {
                        text.erase(text.size() - 2);
                        i++;  // 行ごと消す
                    }
                }
                else {
                    text += c;
                }
            }
            return text;
        }
    };

}  // namespace brgen::nast::kaitai
