/*license*/
#include "value_check.hpp"

#include "../node/access.h"
#include "../node/traverse.h"
#include "../node/util.h"
#include "../parse/unparse.h"

#include <set>

namespace brgen::nast::bind {

    namespace {
        // type が符号なしの整数なら、その型。
        Node<IntType> unsigned_type(Arena& a, Node<Type> type) {
            if (!type) {
                return nullref;
            }
            type = strip_wrappers(a, type);
            if (auto u = type.as_any<UnionType>(); u && u.ref(a)->common_type) {
                type = strip_wrappers(a, u.ref(a)->common_type);
            }
            auto it = type.as_any<IntType>();
            return it && !it.ref(a)->is_signed ? it : Node<IntType>{};
        }
    }  // namespace

    void ValueCheck::check_store(Node<Type> type, Node<Expr> value, const std::string& what) {
        auto it = unsigned_type(a, type);
        if (!it || !value) {
            return;
        }
        value = strip_paren(a, value);
        if (auto c = value.as_any<Cond>()) {
            check_store(type, c.ref(a)->then, what);
            check_store(type, c.ref(a)->els, what);
            return;
        }
        auto v = const_int(a, tables, value);
        if (!v || !v->negative) {
            return;
        }
        auto bits = it.ref(a)->bit_size;
        report(value, "the negative value ", v->text(), " cannot be stored in ", what, " (u", std::to_string(bits), ")",
               "; write u", std::to_string(bits), "(", v->text(), ") to store ", wrap_const(*v, bits, false).text());
    }

    void ValueCheck::check_call(Node<Call> call) {
        auto callee = strip_paren(a, call.ref(a)->callee);
        Node<Ident> name;
        if (auto r = callee.as_any<Reference>()) {
            name = r.ref(a)->name;
        }
        else if (auto m = callee.as_any<MemberAccess>()) {
            name = m.ref(a)->member;
        }
        auto* res = name ? tables.table<Resolution>().get(name) : nullptr;
        auto fn = res ? res->target.as_any<Function>() : Node<Function>{};
        auto args = call.ref(a)->arguments;
        if (!fn || !args) {
            return;
        }
        auto& params = fn.ref(a)->parameters;
        auto& values = args.ref(a)->arguments;
        for (std::size_t i = 0; i < params.size() && i < values.size(); i++) {
            check_store(params[i].ref(a)->type, values[i].ref(a)->value,
                        "argument " + std::string(name_of(a, params[i])) + " of fn " + std::string(name_of(a, fn)));
        }
    }

    void ValueCheck::check_compare(Node<Type> type, Node<Expr> expected) {
        auto it = unsigned_type(a, type);
        if (!it || !expected) {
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

    void ValueCheck::check_bit_cast(Node<BitCast> cast) {
        auto call = cast.ref(a)->base;
        if (!call) {
            return;
        }
        auto args = call.ref(a)->arguments;
        const auto count = std::to_string(args ? args.ref(a)->arguments.size() : 0);
        auto to = cast.ref(a)->type.as_any<FloatType>();
        auto target = cast.ref(a)->target;
        if (!target) {
            report(call, to ? "from_bits expects 1 argument but got " : "to_bits expects no argument but got ", count);
            return;
        }
        if (!to) {
            return;
        }
        const auto bits = to.ref(a)->bit_size;
        const auto width = std::to_string(bits);
        const auto text = unparse_node(a, target);
        const auto name = "f" + width + ".from_bits";
        if (to.ref(a)->endian != Endian::unspec) {
            report(call, "the bits of a value have no byte order; write ", name, "(", text, ")");
            return;
        }
        if (auto v = const_int(a, tables, strip_paren(a, target))) {
            if (v->negative || (bits < 64 && v->magnitude >> bits != 0)) {
                report(target, name, "() takes a value of ", width, " bits, and ", v->text(), " does not fit");
            }
            return;
        }
        auto type = target.ref(a)->type ? strip_wrappers(a, target.ref(a)->type) : Node<Type>{};
        if (auto u = type.as_any<UnionType>(); u && u.ref(a)->common_type) {
            type = strip_wrappers(a, u.ref(a)->common_type);
        }
        auto from = type.as_any<IntType>();
        if (from && !from.ref(a)->is_signed && from.ref(a)->bit_size == bits) {
            return;
        }
        std::string got = !type  ? "a value whose type is not known"
                          : from ? (from.ref(a)->is_signed ? "i" : "u") + std::to_string(from.ref(a)->bit_size)
                                 : kind_text(type.type());
        report(target, name, "() takes an unsigned integer of ", width, " bits but got ", got,
               from ? "; write " + name + "(u" + width + "(" + text + "))" : "");
    }

    void ValueCheck::check_function(Node<Function> fn) {
        auto d = fn.ref(a);
        if (d->return_type && !strip_wrappers(a, d->return_type).as_any<VoidType>()) {
            visit_all(a, d->body, [&](NodeAny n) {
                if (n.as_any<Function>() || n.as_any<Format>()) {
                    return false;
                }
                if (auto ret = n.as_any<Return>()) {
                    check_store(d->return_type, ret.ref(a)->expr, "the return value of fn " + std::string(name_of(a, fn)));
                }
                return true;
            });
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
                else if (auto as = n.as_any<Assign>(); as && as.ref(a)->op == BinaryOp::assign) {
                    check_store(as.ref(a)->assignee.ref(a)->type, as.ref(a)->value, unparse_node(a, as.ref(a)->assignee));
                }
                else if (auto cast = n.as_any<BitCast>()) {
                    check_bit_cast(cast);
                }
                else if (auto call = n.as_any<Call>()) {
                    check_call(call);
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
