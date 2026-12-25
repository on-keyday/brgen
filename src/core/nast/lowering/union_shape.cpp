/*license*/
#include "union_shape.hpp"
#include "../node/traverse.h"
#include "../node/util.h"
#include "../parse/unparse.h"

#include <algorithm>

namespace brgen::nast::lowering {

    namespace {
        // 条件の綴り。書き方の違い (空白、0x10 と 16、余計な括弧) で変わらない形にする。
        std::string canonical(Context& c, Node<Expr> e) {
            auto& a = c.a;
            e = strip_paren(a, e);
            if (auto m = e.as_any<MemberAccess>()) {
                auto name = std::string(ident_text(a, m.ref(a)->member));
                auto base = strip_paren(a, m.ref(a)->base);
                return base.as_any<Self>() ? name : canonical(c, base) + "." + name;
            }
            if (auto r = e.as_any<Reference>()) {
                return std::string(ident_text(a, r.ref(a)->name));  // 定数も名前のまま
            }
            if (auto v = const_int(a, c.tables, e)) {
                return v->text();
            }
            if (auto r = e.as_any<Range>()) {
                auto end = [&](Node<Expr> x) { return x ? canonical(c, x) : std::string{}; };
                return end(r.ref(a)->start) + std::string(to_string(r.ref(a)->op, 1)) + end(r.ref(a)->end);
            }
            if (auto o = e.as_any<OrCond>()) {
                std::string out;
                for (auto& x : o.ref(a)->conds) {
                    out += (out.empty() ? "" : ",") + canonical(c, x);
                }
                return out;
            }
            if (auto u = e.as_any<Unary>()) {
                auto t = canonical(c, u.ref(a)->target);
                bool wrap = static_cast<bool>(strip_paren(a, u.ref(a)->target).as_any<Binary>());
                return std::string(to_string(u.ref(a)->op, 1)) + (wrap ? "(" + t + ")" : t);
            }
            if (auto bin = e.as_any<Binary>()) {
                auto logical = [](BinaryOp op) { return op == BinaryOp::logical_and || op == BinaryOp::logical_or; };
                auto compare = [](BinaryOp op) { return op == BinaryOp::equal || op == BinaryOp::not_equal || op == BinaryOp::less ||
                                                        op == BinaryOp::less_or_eq || op == BinaryOp::grater || op == BinaryOp::grater_or_eq; };
                auto op = bin.ref(a)->op;
                auto side = [&](Node<Expr> x) {
                    auto t = canonical(c, x);
                    auto inner = strip_paren(a, x).as_any<Binary>();
                    bool same = logical(op) && inner && inner.ref(a)->op == op;  // a || b || c
                    bool wrap = inner && !const_int(a, c.tables, inner) && !same && !(logical(op) && compare(inner.ref(a)->op));
                    return wrap ? "(" + t + ")" : t;
                };
                return side(bin.ref(a)->left) + " " + std::string(to_string(op, 1)) + " " + side(bin.ref(a)->right);
            }
            return unparse_node(a, e);
        }

        std::string arm_label(Context& c, Node<Expr> cond) {
            auto& a = c.a;
            cond = strip_paren(a, cond);
            if (auto m = cond.as_any<MemberAccess>()) {
                auto* res = c.tables.table<Resolution>().get(m.ref(a)->member);
                if (res && res->target.as_any<EnumMember>()) {
                    return std::string(ident_text(a, m.ref(a)->member));
                }
            }
            if (auto v = const_int(a, c.tables, cond)) {
                return v->text();
            }
            if (auto o = cond.as_any<OrCond>()) {
                std::string out;
                for (auto& x : o.ref(a)->conds) {
                    out += (out.empty() ? "" : ",") + arm_label(c, x);
                }
                return out;
            }
            return canonical(c, cond);
        }

        bool same_fields(const std::vector<Node<Field>>& l, const std::vector<Node<Field>>& r, Arena& a, const SameType& same) {
            return l.size() == r.size() && std::ranges::all_of(l, [&](auto f) {
                       return std::ranges::any_of(r, [&](auto g) { return name_of(a, f) == name_of(a, g) && same(f, g); });
                   });
        }

        void collect(Context& c, Node<Body> body, UnionArm& arm, const SameType& same) {
            auto& a = c.a;
            for (auto& s : body.ref(a)->statements) {
                if (s.as_any<ExplicitError>()) {
                    arm.fails = true;
                }
                else if (auto f = s.as_any<Field>()) {
                    if (is_layout_field(a, f) && !name_of(a, f).empty() && !strip_wrappers(a, f.ref(a)->type).as_any<StructUnionType>()) {
                        arm.fields.push_back(f);
                    }
                }
                else if (auto b = s.as_any<ConditionalExpr>()) {
                    auto inner = classify_union(c, b, same);
                    if (inner.shape == UnionShape::flat) {
                        auto from = std::ranges::find_if(inner.arms, [](auto& x) { return !x.fails; });
                        arm.fields.insert(arm.fields.end(), from->fields.begin(), from->fields.end());
                    }
                    else if (inner.shape != UnionShape::none) {
                        arm.nested.push_back(b);
                    }
                }
            }
        }
    }  // namespace

    bool is_trial_match(Arena& a, Node<ConditionalExpr> branch) {
        auto m = branch.as_any<Match>();
        if (!m || m.ref(a)->condition) {
            return false;
        }
        return std::ranges::count_if(m.ref(a)->blocks, [&](auto& blk) {
                   auto cs = blk.template as_any<ConditionalStatement>();
                   return !cs || is_default_cond(a, cs.ref(a)->condition);
               }) > 1;
    }

    std::string union_subject(Context& c, Node<ConditionalExpr> branch) {
        auto& a = c.a;
        Node<Expr> subject;
        if (auto m = branch.as_any<Match>()) {
            subject = m.ref(a)->condition;
        }
        if (!subject) {
            for (auto& blk : branch.ref(a)->blocks) {
                if (auto cs = blk.as_any<ConditionalStatement>()) {
                    subject = cs.ref(a)->condition;
                    break;
                }
            }
        }
        std::string out;
        visit_all(a, subject, [&](NodeAny n) {
            if (!out.empty()) {
                return false;
            }
            if (auto m = n.as_any<MemberAccess>()) {
                out = ident_text(a, m.ref(a)->member);
            }
            else if (auto r = n.as_any<Reference>()) {
                out = ident_text(a, r.ref(a)->name);
            }
            return out.empty();
        });
        return out;
    }

    // 既定の腕の無い match が、照合する値の取りうる値を全部腕で覆って
    // いるか。覆っていれば「どの腕にも入らない」経路は無い。値の範囲は
    // 型の幅から取り、腕は定数と定数の範囲だけを数える (それ以外が
    // 混ざれば覆っているとは言わない)。幅は 16 ビットまで。
    bool is_exhaustive(Context& c, Node<Match> m) {
        auto& a = c.a;
        auto cond = m.ref(a)->condition;
        if (!cond) {
            return false;
        }
        auto t = strip_wrappers(a, cond.ref(a)->type);
        if (auto e = t.as_any<EnumType>()) {
            auto base = e.ref(a)->base;
            t = base ? strip_wrappers(a, base.ref(a)->base_type) : Node<Type>{};
        }
        auto it = t.as_any<IntType>();
        if (!it || it.ref(a)->is_signed || it.ref(a)->bit_size > 16) {
            return false;
        }
        std::size_t span = std::size_t(1) << it.ref(a)->bit_size;
        std::vector<bool> covered(span, false);
        for (auto& blk : m.ref(a)->blocks) {
            auto cs = blk.as_any<ConditionalStatement>();
            if (!cs) {
                return false;
            }
            auto p = strip_paren(a, cs.ref(a)->condition);
            std::uint64_t lo = 0, hi = 0;
            if (auto r = p.as_any<Range>()) {
                auto s = const_uint(a, c.tables, r.ref(a)->start);
                auto e = const_uint(a, c.tables, r.ref(a)->end);
                if (!s || !e) {
                    return false;
                }
                lo = *s;
                hi = r.ref(a)->op == BinaryOp::range_inclusive ? *e : *e - 1;
                if (*e == 0 && r.ref(a)->op != BinaryOp::range_inclusive) {
                    continue;  // 空の範囲
                }
            }
            else if (auto v = const_uint(a, c.tables, p)) {
                lo = hi = *v;
            }
            else {
                return false;
            }
            for (auto v = lo; v <= hi && v < span; v++) {
                covered[static_cast<std::size_t>(v)] = true;  // span (高々 65536) より小さい
            }
        }
        for (bool b : covered) {
            if (!b) {
                return false;
            }
        }
        return true;
    }

    UnionInfo classify_union(Context& c, Node<ConditionalExpr> branch, const SameType& same) {
        auto& a = c.a;
        UnionInfo out;
        bool has_default = false;
        for (auto& blk : branch.ref(a)->blocks) {
            UnionArm arm{.block = blk};
            auto cs = blk.as_any<ConditionalStatement>();
            arm.is_default = !cs || is_default_cond(a, cs.ref(a)->condition);
            has_default = has_default || arm.is_default;
            arm.label = arm.is_default ? ".." : arm_label(c, cs.ref(a)->condition);
            collect(c, blk.ref(a)->body, arm, same);
            out.arms.push_back(std::move(arm));
        }
        auto m = branch.as_any<Match>();
        out.fallthrough = !has_default && !(m && is_exhaustive(c, m));
        const UnionArm* first = nullptr;
        std::size_t with_fields = 0;
        bool flat = !out.fallthrough;
        for (auto& arm : out.arms) {
            if (arm.fails) {
                continue;
            }
            with_fields += !arm.fields.empty() || !arm.nested.empty();
            first = first ? first : &arm;
            flat = flat && arm.nested.empty() && same_fields(first->fields, arm.fields, a, same);
        }
        if (with_fields == 0) {
            out.shape = UnionShape::none;
        }
        else if (flat) {
            out.shape = UnionShape::flat;
        }
        else {
            out.shape = with_fields == 1 ? UnionShape::optional : UnionShape::tagged;
        }
        return out;
    }

}  // namespace brgen::nast::lowering
