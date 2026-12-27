/*license*/
#include "implicit_int.hpp"
#include "../node/build.h"
#include "../node/builtin.h"
#include "../node/traverse.h"
#include "../node/util.h"

#include <format>

namespace brgen::nast::lowering {

    Node<Format> format_of_type(Context& c, Node<Type> t) {
        t = t ? strip_wrappers(c.a, t) : t;
        if (auto u = t.as_any<UnionType>()) {
            // 分岐の中で宣言した field。どの分岐でも同じ format ならその format として扱う。
            Node<Format> common;
            for (auto& cand : u.ref(c.a)->candidates) {
                auto field = cand.ref(c.a)->field;
                if (!field) {
                    continue;  // この分岐には無い
                }
                auto fmt = format_of_type(c, field.ref(c.a)->type);
                if (!fmt || (common && fmt != common)) {
                    return nullref;
                }
                common = fmt;
            }
            return common;
        }
        auto st = t.as_any<StructType>();
        return st ? st.ref(c.a)->base.as_any<Format>() : Node<Format>{};
    }

    namespace {
        Node<IntType> int_type(Context& c, Node<Type> t) {
            return t ? strip_wrappers(c.a, t).as_any<IntType>() : Node<IntType>{};
        }
    }  // namespace

    std::vector<Node<Function>> cast_methods(Context& c, Node<Format> fmt) {
        auto& a = c.a;
        std::vector<Node<Function>> out;
        if (!fmt || !fmt.ref(a)->body) {
            return out;
        }
        for (auto& s : fmt.ref(a)->body.ref(a)->statements) {
            auto fn = s.as_any<Function>();
            if (!fn || !fn.ref(a)->parameters.empty()) {
                continue;
            }
            auto desc = is_int_type(name_of(a, fn));
            auto ret = int_type(c, fn.ref(a)->return_type);
            if (!desc || !ret) {
                continue;
            }
            if (ret.ref(a)->is_signed == desc->is_signed && ret.ref(a)->bit_size == desc->bit_size) {
                out.push_back(fn);
            }
        }
        return out;
    }

    Node<Expr> lower_implicit_int(Context& c, Node<Expr> e, Node<Type> want, std::string* why) {
        auto& a = c.a;
        if (!e) {
            return nullref;
        }
        if (auto* got = c.tables.table<LoweredImplicitInt>().get(e)) {
            return got->expr;
        }
        auto fmt = format_of_type(c, e.ref(a)->type);
        if (!fmt) {
            return nullref;
        }
        auto candidates = cast_methods(c, fmt);
        Node<Function> chosen;
        if (auto w = int_type(c, want)) {
            for (auto fn : candidates) {
                auto r = int_type(c, fn.ref(a)->return_type);
                if (r.ref(a)->is_signed == w.ref(a)->is_signed && r.ref(a)->bit_size == w.ref(a)->bit_size) {
                    chosen = fn;
                    break;
                }
            }
        }
        if (!chosen) {
            if (candidates.size() == 1) {
                chosen = candidates[0];
            }
            else if (why) {
                *why = candidates.empty()
                           ? std::format("{} has no cast method (fn u64() -> u64 and the like)", name_of(a, fmt))
                           : std::format("{} has {} cast methods and none returns the wanted type", name_of(a, fmt), candidates.size());
            }
        }
        if (!chosen) {
            return nullref;
        }
        auto loc = e.ref(a).loc();
        Builder b{a, loc};
        auto member = a.make<Ident>(loc);
        member->identifier = std::string(name_of(a, chosen));
        c.tables.table<Resolution>().set(member, Resolution{.target = chosen});
        auto ft = a.make<FunctionType>(loc);
        ft->return_type = chosen.ref(a)->return_type;
        auto ma = a.make<MemberAccess>(loc);
        ma->base = e;
        ma->member = member;
        ma->type = ft;
        auto out = b.call(ma, nullref, chosen.ref(a)->return_type);
        c.tables.table<LoweredImplicitInt>().set(e, LoweredImplicitInt{.expr = out});
        return out;
    }

    void pick_implicit_ints(Context& c, NodeAny root) {
        auto& a = c.a;
        std::vector<Node<ArrayType>> arrays;
        struct Conversion {
            Node<Arguments> args;
            Node<Type> to;
        };
        std::vector<Conversion> conversions;
        std::vector<Node<Expr>> lengths;
        visit_all(a, root, [&](NodeAny n) {
            if (auto arr = n.as_any<ArrayType>()) {
                arrays.push_back(arr);
            }
            else if (auto cast = n.as_any<Cast>()) {
                conversions.push_back({cast.ref(a)->arguments, cast.ref(a)->type});
            }
            else if (auto call = n.as_any<Call>()) {
                // `input.subrange(長さ, 位置)`: typer は長さを型に置いている
                if (auto st = call.ref(a)->type.as_any<StreamType>(); st && st.ref(a)->length && call.ref(a)->arguments) {
                    for (auto& arg : call.ref(a)->arguments.ref(a)->arguments) {
                        lengths.push_back(arg.ref(a)->value);
                    }
                }
                // `Enum(x)`: typer は呼び出しの型を enum にしている
                auto ref = strip_paren(a, call.ref(a)->callee).as_any<Reference>();
                auto* res = ref ? c.tables.table<Resolution>().get(ref.ref(a)->name) : nullptr;
                if (res && res->target.as_any<Enum>()) {
                    conversions.push_back({call.ref(a)->arguments, call.ref(a)->type});
                }
            }
            return true;
        });
        // ノードを作るのは走査の外 (arena の pool が動くため)。
        for (auto arr : arrays) {
            lengths.push_back(arr.ref(a)->length);
        }
        for (auto len : lengths) {
            if (len && !len.as_any<Range>()) {
                lower_implicit_int(c, len, nullref);
            }
        }
        for (auto& conv : conversions) {
            if (!conv.args || !conv.to || conv.args.ref(a)->arguments.size() != 1) {
                continue;
            }
            auto to = strip_wrappers(a, conv.to);
            if (auto e = to.as_any<EnumType>()) {
                auto base = e.ref(a)->base;
                to = base && base.ref(a)->base_type ? strip_wrappers(a, base.ref(a)->base_type) : Node<Type>{};
            }
            else if (!to.as_any<IntType>()) {
                continue;
            }
            lower_implicit_int(c, conv.args.ref(a)->arguments[0].ref(a)->value, to);
        }
    }

}  // namespace brgen::nast::lowering
