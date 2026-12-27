/*license*/
#pragma once
#include "../node/error.h"
#include "../node/traverse.h"
#include "../node/util.h"

#include <format>
#include <string>
#include <vector>

// encode の「値が field の幅に入るか」の検査を外す設定 (ebm2* と同じ。ADR 0051)。読む順:
//
//   入力の file の先頭の `config.<lang>.no_encode_range_check = true|false`
//   > 生成器の --no-encode-range-check > 既定 (検査する)
//
// 効く範囲は import した file の format も含む出力全体。外すと、入らない値は上位の bit が
// 消えて書かれる (bit 群の mask は残るので、隣の field は壊れない)。長さ、添字、期待値の
// 検査は外れない。
//
// `config.<lang>.native_float_cast` / --native-float-cast も同じ順で読む。式の中の f32(x) / f16(x) を
// その言語の普通の変換にする (ADR 0058)。有限の値が無限大に丸まる時の検査と、自分で丸める補助が
// 外れる。f16 は f32 か number で持つので、f16(x) は f32 の値になる。浮動小数 → 整数の検査は残る。

namespace brgen::nast::backend {

    // modules[0] が入力の file。import した file に書いた物は効かないので ignored に文を足す。
    inline expected<bool> check_setting(Arena& a, const std::vector<Node<Module>>& modules, std::string_view key,
                                        bool flag, std::vector<std::string>& ignored) {
        Node<Metadata> found;
        bool value = flag;
        for (auto& s : modules.front().ref(a)->statements) {
            auto m = s.as_any<Metadata>();
            if (!m || m.ref(a)->name != key) {
                continue;
            }
            if (found) {
                return unexpect_loc_error(m, "{} is set twice", key);
            }
            found = m;
            auto args = m.ref(a)->arguments;
            auto lit = args && args.ref(a)->arguments.size() == 1 ? strip_paren(a, args.ref(a)->arguments[0].ref(a)->value).as_any<BoolLiteral>() : Node<BoolLiteral>{};
            if (!lit) {
                return unexpect_loc_error(m, "{} takes true or false", key);
            }
            value = lit.ref(a)->value;
        }
        for (auto mod : modules) {
            Node<Metadata> stray;
            visit_all(a, mod, [&](NodeAny n) {
                if (auto m = n.as_any<Metadata>(); m && m.ref(a)->name == key && !(NodeAny(m) == NodeAny(found)) && !stray) {
                    stray = m;
                }
                return true;
            });
            if (!stray) {
                continue;
            }
            if (NodeAny(mod) == NodeAny(modules.front())) {
                return unexpect_loc_error(stray, "{} must be written at the top of the file", key);
            }
            auto loc = stray.ref(a).loc();
            ignored.push_back(std::format("{}:{}: {} in an imported file has no effect; write it in the file that is generated", loc.line, loc.col, key));
        }
        return value;
    }

}  // namespace brgen::nast::backend
