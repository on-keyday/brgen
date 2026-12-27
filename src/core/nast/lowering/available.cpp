/*license*/
#include "available.hpp"
#include "predicate.hpp"
#include "../node/build.h"
#include "../node/compare.h"
#include "../node/util.h"
#include "../parse/unparse.h"

namespace brgen::nast::lowering {

    namespace {
        // 同じ型か。format と enum は、中身が同じでも別の宣言なら別の型。
        bool same_type(Arena& a, Node<Type> l, Node<Type> r) {
            l = strip_wrappers(a, l);
            r = strip_wrappers(a, r);
            auto declared = [](Node<Type> t) { return t.as_any<StructType>() || t.as_any<EnumType>(); };
            if (declared(l) || declared(r)) {
                return l == r;
            }
            return equivalent(a, l, r);
        }

        // その field があるか。分岐の中の分岐で宣言されていれば、型がまた
        // UnionType になっているので、内側の条件まで降りて掛け合わせる。
        Node<Expr> field_available(Context& c, Node<Field> f, Node<Type> want, lexer::Loc loc) {
            auto& a = c.a;
            Builder b{a, loc};
            if (!f) {
                return b.bool_lit(false);  // その分岐では宣言されていない
            }
            auto ty = strip_wrappers(a, f.ref(a)->type);
            if (auto u = ty.as_any<UnionType>()) {
                auto ud = u.ref(a);
                return branch_chain(c, ud->candidates, ud->cond, b.bool_type(), b.bool_lit(false),
                                    loc, [&](auto cd) {
                                        return field_available(c, cd->field, want, loc);
                                    });
            }
            if (!want) {
                return b.bool_lit(true);
            }
            // 型を訊かれている形 (`available(x, u8)`)。候補の型が一致する分岐
            // だけが真。
            return b.bool_lit(same_type(a, ty, want));
        }

        // その field が取りうる型。分岐の中の分岐も降りる。
        void collect_types(Arena& a, Node<Type> t, std::vector<Node<Type>>& out) {
            auto ty = strip_wrappers(a, t);
            if (auto u = ty.as_any<UnionType>()) {
                for (auto& cd : u.ref(a)->candidates) {
                    if (auto f = cd.ref(a)->field) {
                        collect_types(a, f.ref(a)->type, out);
                    }
                }
                return;
            }
            for (auto& have : out) {
                if (same_type(a, have, t)) {
                    return;
                }
            }
            out.push_back(t);
        }

        expected<void> check_selected_type(Context& c, Node<Available> av, Node<Type> want) {
            auto& a = c.a;
            if (auto id = want.as_any<IdentType>()) {
                auto* r = c.tables.table<Resolution>().get(id.ref(a)->ident);
                if (!r || (!r->target.as_any<Format>() && !r->target.as_any<Enum>())) {
                    return unexpect_loc_error(id, "{} is not a format or an enum", unparse_node(a, want));
                }
            }
            std::vector<Node<Type>> types;
            collect_types(a, av.ref(a)->target.ref(a)->type, types);
            std::string names;
            for (auto& have : types) {
                if (same_type(a, have, want)) {
                    return {};
                }
                names += (names.empty() ? "" : ", ") + unparse_node(a, have);
            }
            return unexpect_loc_error(av, "{} is always false: the type of {} is {}", unparse_node(a, av),
                                      unparse_node(a, av.ref(a)->target), names);
        }
    }  // namespace

    expected<Node<Expr>> lower_available(Context& c, Node<Available> av) {
        auto& a = c.a;
        if (auto* got = c.tables.table<LoweredAvailable>().get(av)) {
            return got->expr;
        }
        auto d = av.ref(a);
        if (!d->target || !d->target.ref(a)->type) {
            return unexpect_loc_error(av, "available() without a target of a known type");
        }
        auto loc = av.ref(a).loc();
        Builder b{a, loc};

        Node<Type> want = d->selected_type ? d->selected_type.ref(a)->literal : nullref;
        if (want) {
            if (auto ok = check_selected_type(c, av, want); !ok) {
                return unexpect(std::move(ok.error()));
            }
        }
        auto u = strip_wrappers(a, d->target.ref(a)->type).as_any<UnionType>();
        if (!u) {
            // 分岐で宣言された field ではない = いつでもある。
            return b.bool_lit(true);
        }
        // 裸の target は bind/receiver がレシーバを実体化した形で来る。base が
        // Self でなければ原文で修飾されていたもので、条件はその base のほうの
        // インスタンスについて訊いている。畳んだ式を WithReceiver で包み、
        // 中の Self をその base に読み替えさせる。
        Node<Expr> receiver;
        if (!referenced_name(a, d->target)) {
            auto ma = d->target.as_any<MemberAccess>();
            if (!ma) {
                return unexpect_loc_error(av, "available() of something that is not a field");
            }
            receiver = ma.ref(a)->base;
            if (!receiver) {
                return unexpect_loc_error(av, "available() of a member without a base");
            }
        }
        auto ud = u.ref(a);
        auto e = branch_chain(c, ud->candidates, ud->cond, b.bool_type(), b.bool_lit(false), loc,
                              [&](auto cd) { return field_available(c, cd->field, want, loc); });
        if (e && receiver) {
            auto wrapped = a.make<WithReceiver>(loc);
            wrapped->receiver = receiver;
            wrapped->expr = e;
            wrapped->type = e.ref(a)->type;
            e = wrapped;
        }
        if (!e) {
            return unexpect_loc_error(av, "cannot lower available()");
        }
        c.tables.table<LoweredAvailable>().set(av, LoweredAvailable{.expr = e});
        return e;
    }

}  // namespace brgen::nast::lowering
