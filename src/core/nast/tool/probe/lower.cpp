/*license*/
// `nast_probe lower` — 三項 / match / 範囲比較 / 整数とバイト列。明細は綴りに
// 戻して出す (合成した木の正しさは .bgn として眺めるのが一番速い)。
#include "../../node/console.h"
#include "probe.hpp"
#include "../../query/lower_view.hpp"
#include "../../lowering/available.hpp"
#include "../../lowering/conditional.hpp"
#include "../../lowering/enum_defined.hpp"
#include "../../lowering/field_io.hpp"
#include "../../lowering/int_bytes.hpp"
#include "../../lowering/match_to_if.hpp"
#include "../../lowering/predicate.hpp"
#include "../../lowering/self_ref.hpp"
#include "../../lowering/stream_io.hpp"
#include "../../lowering/union_shape.hpp"
#include "../../node/build.h"
#include "../../node/compare.h"
#include "../../node/util.h"
#include "../../parse/unparse.h"

#include <set>


namespace brgen::nast::probe {

    namespace {

        // 集計側。field の読み書きが組めるかどうかを数える。組めない理由は
        // 型で分けて出す (次に何を足すかの目安になる)。
        void count_field(Program& p, lowering::Context& c, Node<Field> f, std::uint32_t id, Hist& hist) {
            auto& a = p.arena;
            auto ty = f.ref(a)->type;
            if (!ty || name_of(a, f).empty() || !is_layout_field(a, f)) {
                // 無名の合成 field と、名前解決のための同名 field (UnionType) は
                // 読み書きの対象ではない。数えると分母が膨らむ。
                return;
            }
            // 引数の内訳。位置で書かれたものは assert に落ちるので組めた側に
            // 入るが、名前つきが付いた field は組めない。次に何を足すかの目安。
            auto args = field_args(a, f);
            if (args.positional) {
                hist["field arg: positional (expected value)"]++;
                // 期待値は assert に落ちるが、落とせるのは読み書きが組める
                // field だけ。型で内訳を出す。
                auto at = strip_wrappers(a, ty);
                hist[std::format("  expected value type: {}", at ? to_string(at.type()) : "(no type)")]++;
            }
            if (args.named) {
                hist["field arg: named"]++;
                // 何が名前つきで来るのか。左辺の綴りで数える。
                if (auto all = f.ref(a)->arguments.ref(a)) {
                    for (auto& arg : all->arguments) {
                        auto na = arg.as_any<NamedArgument>();
                        if (!na) {
                            continue;
                        }
                        hist[std::format("  named argument: {}",
                                         unparse_node(a, na.ref(a)->name))]++;
                    }
                }
            }
            auto loc = a.header_at(id)->loc;
            Builder b{a, loc};
            auto buf = b.ref("buf");
            auto off = b.ref("o");
            auto target = lowering::field_ref(c, f);
            if (lowering::lower_field_decode(c, f, target, buf, off)) {
                hist["field: built"]++;
                if (args.positional) {
                    hist["  of which with an expected-value assert"]++;
                }
                return;
            }
            if (args.named || args.positional > 1) {
                hist["field: refused (arguments)"]++;
                return;
            }
            auto stripped = strip_wrappers(a, ty);
            auto kind = stripped ? to_string(stripped.type()) : "(no type)";
            hist[std::format("field: refused ({})", kind)]++;
        }

    }  // namespace

    void run_lower(Program& p, bool detail, Hist& hist) {
        auto& a = p.arena;
        lowering::Context c{a, p.tables};
        // 走査を分けても、数えるのは元の木にあるものだけ。前の段が合成した
        // ノード (combine_int_either が作る三項など) を後の段が拾わないよう、
        // 範囲は始める前に固定して共有する。
        auto last = a.node_count();
        // 分岐の値の形。型は構造の一致で比べる (言語ごとの型の統合は数えない)。
        each_node<Format>(a, last, [&](Node<Format> f) {
            auto type = [&](Node<Field> x) { return strip_wrappers(a, x.ref(a)->type); };
            auto same = [&](Node<Field> l, Node<Field> r) { return equivalent(a, type(l), type(r)); };
            // TS の number / bigint の分け方 (32 ビットを超えるかどうか) で比べる。
            auto same_number = [&](bool bigint) {
                return [&, bigint](Node<Field> l, Node<Field> r) {
                    auto li = type(l).template as_any<IntType>(), ri = type(r).template as_any<IntType>();
                    if (li && ri) {
                        return !bigint || (li.ref(a)->bit_size > 32) == (ri.ref(a)->bit_size > 32);
                    }
                    return same(l, r);
                };
            };
            std::size_t tagged = 0;
            for (auto& s : f.ref(a)->body.ref(a)->statements) {
                auto b = s.as_any<ConditionalExpr>();
                if (!b) {
                    continue;
                }
                auto info = lowering::classify_union(c, b, same);
                static constexpr std::string_view names[] = {"none", "flat", "optional", "tagged"};
                hist[std::format("branch: {}", names[static_cast<std::size_t>(info.shape)])]++;
                auto num = lowering::classify_union(c, b, same_number(false)).shape;
                auto big = lowering::classify_union(c, b, same_number(true)).shape;
                if (num != big) {
                    hist[std::format("branch: shape depends on bigint ({})", name_of(a, f))]++;
                }
                for (auto& arm : info.arms) {
                    if (detail && info.shape == lowering::UnionShape::tagged) {
                        print_line(stdout, "label {}: {}", name_of(a, f), arm.label);
                    }
                }
                tagged += info.shape == lowering::UnionShape::tagged;
                std::set<std::string> labels;
                for (auto& arm : info.arms) {
                    if (!arm.nested.empty()) {
                        hist["branch arm: with a nested union"]++;
                    }
                    if (info.shape == lowering::UnionShape::tagged && !labels.insert(arm.label).second) {
                        hist["branch arm: duplicate label"]++;
                        hist[std::format("  duplicate label: {} `{}`", name_of(a, f), arm.label)]++;
                    }
                }
            }
            if (tagged) {
                hist[std::format("format with {} tagged branches", tagged)]++;
                if (tagged > 1) {
                    hist[std::format("  more than one: {}", name_of(a, f))]++;
                }
            }
        });
        each_node<Match>(a, last, [&](Node<Match> m) {
            if (auto if_ = lowering::lower_match(c, m)) {
                hist["match -> if"]++;
                if (detail) {
                    print_text("{}", query::lower_text(p, m));
                }
            }
        });
        each_node<Field>(a, [&](Node<Field> f) {
            if (detail) {
                print_text("{}", query::lower_text(p, f));
            }
            else {
                count_field(p, c, f, f.id(), hist);
            }
        });
        each_node<Available>(a, last, [&](Node<Available> av) {
            auto e = lowering::lower_available(c, av);
            if (!e) {
                hist["available (refused)"]++;
                if (detail) {
                    print_text("{}", query::lower_text(p, av));
                }
                return;
            }
            hist["available -> expression"]++;
            if (detail) {
                print_text("{}", query::lower_text(p, av));
            }
        });
        each_node<MemberAccess>(a, last, [&](Node<MemberAccess> ma) {
            if (auto e = lowering::lower_enum_is_defined(c, ma)) {
                hist["is_defined -> comparison"]++;
                if (detail) {
                    print_text("{}", query::lower_text(p, ma));
                }
            }
        });
        each_node<Binary>(a, last, [&](Node<Binary> bin) {
            if (auto e = lowering::lower_range_compare(c, bin)) {
                hist["range compare -> comparison"]++;
                if (detail) {
                    print_text("{}", query::lower_text(p, bin));
                }
            }
        });
        each_node<Cond>(a, last, [&](Node<Cond> cond) {
            auto* low = lowering::lower_conditional(c, cond);
            if (!low) {
                hist["ternary (no type, cannot lower)"]++;
                if (detail) {
                    print_text("{}", query::lower_text(p, cond));
                }
                return;
            }
            hist["ternary -> if"]++;
            if (detail) {
                print_text("{}", query::lower_text(p, cond));
            }
        });
    }

}  // namespace brgen::nast::probe
