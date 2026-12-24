/*license*/
#include "implicit_int.hpp"
#include "../node/build.h"
#include "../node/builtin.h"
#include "../node/traverse.h"
#include "../node/util.h"

#include <format>

namespace brgen::nast::lowering {

    namespace {
        Node<Format> format_of_type(Context& c, Node<Type> t) {
            auto st = t ? strip_wrappers(c.a, t).as_any<StructType>() : Node<StructType>{};
            return st ? st.ref(c.a)->base.as_any<Format>() : Node<Format>{};
        }

        Node<IntType> int_type(Context& c, Node<Type> t) {
            return t ? strip_wrappers(c.a, t).as_any<IntType>() : Node<IntType>{};
        }

        bool is_compare(BinaryOp op) {
            switch (op) {
                case BinaryOp::equal:
                case BinaryOp::not_equal:
                case BinaryOp::less:
                case BinaryOp::less_or_eq:
                case BinaryOp::grater:
                case BinaryOp::grater_or_eq:
                    return true;
                default:
                    return false;
            }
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
        std::vector<Node<Binary>> compares;
        visit_all(a, root, [&](NodeAny n) {
            if (auto arr = n.as_any<ArrayType>()) {
                arrays.push_back(arr);
            }
            else if (auto bin = n.as_any<Binary>(); bin && is_compare(bin.ref(a)->op)) {
                compares.push_back(bin);
            }
            return true;
        });
        // ノードを作るのは走査の外 (arena の pool が動くため)。
        for (auto arr : arrays) {
            auto len = arr.ref(a)->length;
            if (len && !len.as_any<Range>()) {
                lower_implicit_int(c, len, nullref);
            }
        }
        for (auto bin : compares) {
            auto l = bin.ref(a)->left;
            auto r = bin.ref(a)->right;
            auto lt = l ? strip_wrappers(a, l.ref(a)->type) : Node<Type>{};
            auto rt = r ? strip_wrappers(a, r.ref(a)->type) : Node<Type>{};
            auto is_int = [&](Node<Type> t) {
                return t && (t.as_any<IntType>() || t.as_any<IntLiteralType>());
            };
            if (format_of_type(c, lt) && is_int(rt)) {
                lower_implicit_int(c, l, rt);
            }
            else if (format_of_type(c, rt) && is_int(lt)) {
                lower_implicit_int(c, r, lt);
            }
        }
    }

}  // namespace brgen::nast::lowering
