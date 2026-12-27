/*license*/
#pragma once
#include "../node/access.h"
#include "../node/traverse.h"

#include <unordered_map>
#include <unordered_set>

// 木のノードを別のノードに差し替える段 (bind/receiver、typer の後の BitCast) が共有する道具。

namespace brgen::nast::bind {

    // 表の中から指されているノードを渡す。表そのものは書き換えない
    // (中の Node は読むだけで、差し替えはノード側のスロットで起きる)。
    inline void walk_tables(Arena& a, const SideTables& tables, auto&& fn) {
        // flag の表は値を持たないので、entry が来ない形でも呼ばれる。
        auto walk_entry = [&](const auto& entry) {
            entry.for_each_field([&](const char*, const auto& v, bool) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (node_of<T>::is_node) {
                    if (v) {
                        fn(NodeAny(v));
                    }
                }
                else if constexpr (vector_of<T>::is_vector) {
                    for (auto& e : v) {
                        if (e) {
                            fn(NodeAny(e));
                        }
                    }
                }
            });
        };
        tables.for_each_table([&](const char*, const auto& table) {
            table.for_each_entry([&](std::uint32_t, const auto&... entry) {
                (walk_entry(entry), ...);
            });
        });
    }

    // 差し替え表に沿ってスロットを書き換える。**ノードは作らない** —
    // arena の pool は vector で、for_each_field の間はそのノードの実体を
    // 掴んだままなので、途中で make すると移動して無効になる。作るのは
    // 走査の外で済ませてある。
    template <class N>
    struct Rewriter {
        Arena& a;
        const std::unordered_map<std::uint32_t, N>& repl;
        std::unordered_set<std::uint32_t> seen;

        template <class M>
        void rewrite(M& slot) {
            if constexpr (std::is_assignable_v<M&, N>) {
                auto it = repl.find(slot.id());
                if (it == repl.end()) {
                    return;
                }
                slot = it->second;
            }
        }

        void run(NodeAny id) {
            if (!id || !seen.insert(id.id()).second) {
                return;
            }
            visit_node_type(id.type(), [&](auto tag) {
                using U = typename decltype(tag)::type;
                auto d = id.as_any<U>().ref(a);
                if (!d) {
                    return;
                }
                d->for_each_field([&](const char*, auto& v, bool weak) {
                    // **weak も差し替えるし、weak の先へも降りる。** 元の
                    // ノードは置き換えるので (書き換えではない)、weak を
                    // そのままにすると木から外れた参照を指し続ける。
                    // match の主語のように weak からしか指されていない式も
                    // ある。循環は seen で止まる。
                    (void)weak;
                    using T = std::decay_t<decltype(v)>;
                    if constexpr (node_of<T>::is_node) {
                        if (v) {
                            rewrite(v);
                            run(NodeAny(v));
                        }
                    }
                    else if constexpr (vector_of<T>::is_vector) {
                        for (auto& e : v) {
                            if (e) {
                                rewrite(e);
                                run(NodeAny(e));
                            }
                        }
                    }
                });
            });
        }
    };

}  // namespace brgen::nast::bind
