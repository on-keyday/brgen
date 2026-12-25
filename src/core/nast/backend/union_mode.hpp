/*license*/
#pragma once
#include "../node/error.h"
#include "../node/traverse.h"
#include "../node/util.h"

#include <fnet/util/base64.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

// 分岐の中の field の持ち方を選ぶ `config.<lang>.union`。近い方が勝つ:
//
//   format の中 > 外側の format > file の先頭 > 生成器の flag か既定 (fallback)
//
// import した file には引き継がない。知らない値、同じ場所に 2 回書いた物、format と
// file の直下でない所に書いた物は error。

namespace brgen::nast::backend {

    // format の id から、選んだ値へ。
    using UnionModes = std::map<std::uint32_t, std::string>;

    inline expected<UnionModes> union_modes(Arena& a, const std::vector<Node<Module>>& modules, std::string_view key,
                                            const std::vector<std::string_view>& allowed, std::string_view fallback) {
        UnionModes out;
        std::set<std::uint32_t> handled;
        auto choices = [&] {
            std::string s;
            for (auto v : allowed) {
                s += std::string(s.empty() ? "" : " or ") + "\"" + std::string(v) + "\"";
            }
            return s;
        }();
        auto mode_in = [&](auto& statements, const std::string& outer) -> expected<std::string> {
            Node<Metadata> found;
            std::string value = outer;
            for (auto& s : statements) {
                auto m = s.template as_any<Metadata>();
                if (!m || m.ref(a)->name != key) {
                    continue;
                }
                if (found) {
                    return unexpect_loc_error(m, "{} is set twice in the same place", key);
                }
                found = m;
                handled.insert(m.id());
                auto args = m.ref(a)->arguments;
                auto lit = args && args.ref(a)->arguments.size() == 1 ? strip_paren(a, args.ref(a)->arguments[0].ref(a)->value).template as_any<StrLiteral>() : Node<StrLiteral>{};
                std::string text;
                if (!lit || !futils::base64::decode(lit.ref(a)->binary_value, text)) {
                    return unexpect_loc_error(m, "{} must be a string: {}", key, choices);
                }
                if (std::ranges::find(allowed, text) == allowed.end()) {
                    return unexpect_loc_error(m, "unknown value \"{}\" for {}; use {}", text, key, choices);
                }
                value = text;
            }
            return value;
        };
        auto walk = [&](auto&& self, auto& statements, const std::string& mode) -> expected<void> {
            for (auto& s : statements) {
                auto f = s.template as_any<Format>();
                if (!f) {
                    continue;
                }
                auto& inner = f.ref(a)->body.ref(a)->statements;
                auto m = mode_in(inner, mode);
                if (!m) {
                    return unexpect(std::move(m.error()));
                }
                out[f.id()] = *m;
                auto r = self(self, inner, *m);
                if (!r) {
                    return r;
                }
            }
            return {};
        };
        for (auto mod : modules) {
            auto& top = mod.ref(a)->statements;
            auto m = mode_in(top, std::string(fallback));
            if (!m) {
                return unexpect(std::move(m.error()));
            }
            auto r = walk(walk, top, *m);
            if (!r) {
                return unexpect(std::move(r.error()));
            }
            Node<Metadata> stray;
            visit_all(a, mod, [&](NodeAny n) {
                if (auto meta = n.as_any<Metadata>(); meta && meta.ref(a)->name == key && !handled.contains(meta.id())) {
                    stray = stray ? stray : meta;
                }
                return true;
            });
            if (stray) {
                return unexpect_loc_error(stray, "{} must be written directly in a format or at the top of the file", key);
            }
        }
        return out;
    }

}  // namespace brgen::nast::backend
