/*license*/
#include "value_check.hpp"

#include "../node/access.h"
#include "../node/traverse.h"
#include "../node/util.h"

#include <set>

namespace brgen::nast::bind {

    void ValueCheck::check_compare(Node<Type> type, Node<Expr> expected) {
        if (!type || !expected) {
            return;
        }
        type = strip_wrappers(a, type);
        if (auto u = type.as_any<UnionType>(); u && u.ref(a)->common_type) {
            type = strip_wrappers(a, u.ref(a)->common_type);
        }
        auto it = type.as_any<IntType>();
        if (!it || it.ref(a)->is_signed) {
            return;
        }
        expected = strip_paren(a, expected);
        if (auto r = expected.as_any<Range>()) {
            check_compare(type, r.ref(a)->start);
            check_compare(type, r.ref(a)->end);
            return;
        }
        if (auto any = expected.as_any<OrCond>()) {
            for (auto& c : any.ref(a)->conds) {
                check_compare(type, c);
            }
            return;
        }
        auto v = const_int(a, tables, expected);
        if (!v || !v->negative) {
            return;
        }
        auto bits = it.ref(a)->bit_size;
        report(expected, "an unsigned value (u", std::to_string(bits), ") cannot be compared with the negative value ", v->text(),
               "; write u", std::to_string(bits), "(", v->text(), ") to compare with ", wrap_const(*v, bits, false).text());
    }

    void ValueCheck::check_function(Node<Function> fn) {
        auto d = fn.ref(a);
        if (d->return_type && !strip_wrappers(a, d->return_type).as_any<VoidType>()) {
            return;
        }
        visit_all(a, d->body, [&](NodeAny n) {
            if (n.as_any<Function>() || n.as_any<Format>()) {
                return false;
            }
            if (auto ret = n.as_any<Return>(); ret && ret.ref(a)->expr) {
                auto type = ret.ref(a)->expr.ref(a)->type;
                auto stripped = type ? strip_wrappers(a, type) : Node<Type>{};
                std::string example = "T";
                if (auto it = stripped.as_any<IntType>()) {
                    // ビット幅の半端な計算の型 (u5 など) は、収まるバイト境界の幅で例を出す。
                    std::size_t bits = 8;
                    while (bits < it.ref(a)->bit_size && bits < 64) {
                        bits *= 2;
                    }
                    example = (it.ref(a)->is_signed ? "i" : "u") + std::to_string(bits);
                }
                else if (stripped.as_any<BoolType>()) {
                    example = "bool";
                }
                else if (auto en = stripped.as_any<EnumType>()) {
                    example = name_of(a, en.ref(a)->base);
                }
                report(n, "fn ", name_of(a, fn), " returns a value but has no return type; write the type after the parameters, like `fn ",
                       name_of(a, fn), "(...) -> ", example, ":`");
            }
            return true;
        });
    }

    void ValueCheck::run(const std::vector<Node<Module>>& modules) {
        std::set<std::uint32_t> seen;
        for (auto mod : modules) {
            visit_all(a, mod, [&](NodeAny n) {
                if (!seen.insert(n.id()).second) {
                    return true;
                }
                if (auto fn = n.as_any<Function>()) {
                    check_function(fn);
                }
                else if (auto b = n.as_any<Binary>()) {
                    auto d = b.ref(a);
                    switch (d->op) {
                        case BinaryOp::equal:
                        case BinaryOp::not_equal:
                        case BinaryOp::less:
                        case BinaryOp::less_or_eq:
                        case BinaryOp::grater:
                        case BinaryOp::grater_or_eq:
                            // 定数どうしの比較は、値がその場で決まるので対象にしない。
                            if (!const_int(a, tables, d->left)) {
                                check_compare(d->left.ref(a)->type, d->right);
                            }
                            if (!const_int(a, tables, d->right)) {
                                check_compare(d->right.ref(a)->type, d->left);
                            }
                            break;
                        default:
                            break;
                    }
                }
                else if (auto m = n.as_any<Match>(); m && m.ref(a)->condition) {
                    for (auto& block : m.ref(a)->blocks) {
                        if (auto cs = block.as_any<ConditionalStatement>()) {
                            check_compare(m.ref(a)->condition.ref(a)->type, cs.ref(a)->condition);
                        }
                    }
                }
                else if (auto f = n.as_any<Field>()) {
                    if (auto args = field_args(a, f); args.expected) {
                        auto type = strip_wrappers(a, f.ref(a)->type);
                        while (auto arr = type.as_any<ArrayType>()) {
                            type = strip_wrappers(a, arr.ref(a)->element_type);
                        }
                        check_compare(type, args.expected);
                    }
                }
                return true;
            });
        }
    }

}  // namespace brgen::nast::bind
