/*license*/
#pragma once
#include "codec.hpp"
#include "function.hpp"
#include "names.hpp"
#include "safe_reads.hpp"
#include "../lowering/follow.hpp"
#include "../lowering/implicit_int.hpp"
#include "../lowering/match_to_if.hpp"
#include "../lowering/predicate.hpp"
#include "../lowering/union_shape.hpp"
#include "../node/access.h"
#include "../parse/unparse.h"

#include <fnet/util/base64.h>

#include <algorithm>
#include <deque>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

// 宣言で書く言語 (nast2kaitai の .ksy、nast2wirespec の .wspec) に共通の物。
//
// どちらも文が無いので、nast の木を文に下ろさずに、次の形に直して書く:
//   腕         囲む条件を `and` でつないだ、field ごとの条件 (Scope::make_arms)
//   同じ名前   腕の名前を後ろに足して分ける (Scope::name_fields)
//   fn         呼ぶ所に 1 つの式として展開する (FnInline)。失敗する fn は、失敗しない条件も返す
//   入口       最後の format か、名指しされた format (choose_root)
//
// 式の書き方 (演算子の強さ、整数の幅) は言語ごとに違うので、式を書くのは使う側。

#ifndef MAYBE_VOID
#define MAYBE_VOID(x, v)                                                 \
    auto x##_nast_maybe = (v);                                           \
    if (!x##_nast_maybe) {                                               \
        return brgen::nast::unexpect(std::move(x##_nast_maybe.error())); \
    }
#endif

namespace brgen::nast::backend::declarative {
    using Wide = __int128;

    // s の i 番目から始まる ASCII でない文字の綴り u<16 進> (ADR 0044)。i は文字の最後の byte へ進む。
    inline std::string letter_code(std::string_view s, std::size_t& i) {
        const auto first = static_cast<unsigned char>(s[i]);
        const std::size_t size = std::min<std::size_t>(first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4, s.size() - i);
        std::uint32_t code = first & (0xffu >> (size + 1));
        for (std::size_t k = 1; k < size; k++) {
            code = code << 6 | (static_cast<unsigned char>(s[i + k]) & 0x3fu);
        }
        i += size - 1;
        return std::format("u{:x}", code);
    }

    // PayloadLength -> payload_length、UDPHeader -> udp_header、IPv4Header -> ipv4_header。
    // ASCII でない文字は u<16 進> (大きい -> u5927u304du3044、ADR 0044): .ksy の名前は ASCII だけで、
    // 捨てると 大きい と 長さ が同じ名前になる。
    inline std::string snake(std::string_view s) {
        auto upper = [](char c) { return 'A' <= c && c <= 'Z'; };
        auto lower = [](char c) { return 'a' <= c && c <= 'z'; };
        auto digit = [](char c) { return '0' <= c && c <= '9'; };
        std::string out;
        for (std::size_t i = 0; i < s.size(); i++) {
            const char c = s[i];
            if (static_cast<unsigned char>(c) >= 0x80) {
                out += letter_code(s, i);
                continue;
            }
            if (!upper(c) && !lower(c) && !digit(c)) {
                if (!out.empty() && out.back() != '_') {
                    out += '_';
                }
                continue;
            }
            if (upper(c) && i > 0) {
                const bool after_word = lower(s[i - 1]) || digit(s[i - 1]);
                const bool starts_word = upper(s[i - 1]) && i + 2 < s.size() && lower(s[i + 1]) && lower(s[i + 2]);
                if ((after_word || starts_word) && out.back() != '_') {
                    out += '_';
                }
            }
            out += upper(c) ? char(c - 'A' + 'a') : c;
        }
        while (!out.empty() && out.back() == '_') {
            out.pop_back();
        }
        if (out.empty() || digit(out[0])) {
            out = "n" + out;
        }
        return out;
    }
    inline Wide power(std::size_t bits) {
        return Wide(1) << bits;
    }

    inline std::string decimal(Wide v) {
        const bool negative = v < 0;
        auto n = negative ? -static_cast<unsigned __int128>(v) : static_cast<unsigned __int128>(v);
        std::string out;
        do {
            out.insert(out.begin(), char('0' + int(n % 10)));
            n /= 10;
        } while (n);
        return negative ? "-" + out : out;
    }
    // 式の強さ。「そのまま演算子の隣に置けるか」だけを持つ。
    enum : int {
        prec_or = 20,
        prec_and = 30,
        prec_not = 40,
        prec_compare = 50,
        prec_arith = 80,
        prec_atom = 100,
    };

    // 言語の式の値。text と prec と k (bool_ と none を持つ) が要る。
    template <class V>
    concept ExprValue = requires(V v) {
        { v.text } -> std::convertible_to<std::string>;
        { v.prec } -> std::convertible_to<int>;
        V::K::bool_;
        V::K::none;
        { V::truth(std::string(), 0) } -> std::same_as<V>;
    };

    template <ExprValue V>
    std::string place(const V& v, int at_least) {
        return v.prec >= at_least ? v.text : "(" + v.text + ")";
    }

    template <ExprValue V>
    V not_(const V& v) {
        if (v.text == "true" || v.text == "false") {
            return V::truth(v.text == "true" ? "false" : "true", prec_atom);
        }
        return V::truth("not " + place(v, prec_atom), prec_not);
    }

    template <ExprValue V>
    V both(const V& l, const V& r) {
        if (l.text == "true" || r.text == "false") {
            return r;
        }
        if (r.text == "true" || l.text == "false") {
            return l;
        }
        return V::truth(place(l, prec_and) + " and " + place(r, prec_and), prec_and);
    }

    template <ExprValue V>
    V either(const V& l, const V& r) {
        if (l.text == "false" || r.text == "true") {
            return r;
        }
        if (r.text == "false" || l.text == "true") {
            return l;
        }
        return V::truth(place(l, prec_or) + " or " + place(r, prec_or), prec_or);
    }

    struct FieldInfo {
        Node<Field> field;
        std::string id;    // 腕の名前まで付けた物
        std::string base;  // .bgn の名前から作った物
        Node<Expr> guard;  // 囲む分岐の条件 (null ならいつも在る)
        std::vector<std::string> labels;
        std::uint32_t branch = 0;  // 直に囲む分岐
        std::size_t branch_arms = 0;
        bool branch_exhaustive = false;
    };

    // 腕の条件。前の腕に入らなかった事も足す。同じ値を違う定数と比べる match では要らない。
    struct Arm {
        Node<Body> body;
        Node<Expr> condition;
        std::string label;
    };
    // format の中の、読む field の一覧。
    struct Fields {
        Node<Format> fmt;
        std::deque<FieldInfo> fields;
        std::map<std::string, std::vector<FieldInfo*>> by_base;
        std::optional<LocError> bad;
    };

    // 木と表を見るだけの物。
    struct Scope {
        Arena& a;
        SideTables& tables;
        lowering::Context lc;
        std::string_view form;  // error の中での呼び方 (".ksy")
        std::map<std::uint32_t, std::pair<std::vector<Arm>, bool>> arms_made;

        Scope(Arena& a, SideTables& t, std::string_view form)
            : a(a), tables(t), lc{a, t}, form(form) {}

        Builder builder(NodeAny n) {
            return Builder{a, n.ref(a).loc()};
        }

        Node<Type> bare(Node<Type> t) {
            return t ? strip_wrappers(a, t) : t;
        }

        Node<Statement> target_of(Node<Ident> name) {
            auto* r = tables.table<Resolution>().get(name);
            return r ? r->target : Node<Statement>{};
        }

        // 整数 (と、下地のある enum、共通の型のある union) の幅。整数でなければ 0。
        std::pair<std::size_t, bool> int_width(Node<Type> t) {
            t = bare(t);
            if (auto u = t.as_any<UnionType>()) {
                t = bare(u.ref(a)->common_type);
            }
            if (auto et = t.as_any<EnumType>()) {
                t = bare(et.ref(a)->base.ref(a)->base_type);
            }
            auto it = t.as_any<IntType>();
            return it ? std::pair{std::size_t(it.ref(a)->bit_size), bool(it.ref(a)->is_signed)} : std::pair{std::size_t(0), false};
        }
        // u4 や u24 の途中の値は型の幅で切らず、nast2go と nast2ts と同じ 8 / 16 / 32 / 64 bit で計算する
        // (test/compute_width_test.py)。
        static std::size_t compute_width(std::size_t bits) {
            return bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : std::max<std::size_t>(bits, 64);
        }

        // 宣言の後でまた代入される変数か。
        std::optional<std::set<std::uint32_t>> reassigned;
        bool is_reassigned(Node<VariableDefinition> def) {
            if (!reassigned) {
                reassigned.emplace();
                each_node<Assign>(a, [&](Node<Assign> as) {
                    auto root = strip_paren(a, as.ref(a)->assignee);
                    while (auto ix = root.as_any<Index>()) {
                        root = strip_paren(a, ix.ref(a)->base);
                    }
                    if (auto name = root ? referenced_name(a, root) : Node<Ident>{}) {
                        if (auto to = target_of(name)) {
                            reassigned->insert(to.id());
                        }
                    }
                });
            }
            return reassigned->contains(def.id());
        }
        // id は、.bgn の名前から言語の名前を作る関数。
        template <class Id>
        void name_fields(Fields& out, Node<Format> f, Id&& id) {
            out.fmt = f;
            std::vector<std::string> labels;
            if (auto r = scan(out, f.ref(a)->body, nullref, labels, 0, 0, false, id); !r) {
                out.bad = r.error();
            }
            for (auto& fi : out.fields) {
                if (!fi.base.empty()) {
                    out.by_base[fi.base].push_back(&fi);
                }
            }
            std::set<std::string> used;
            for (auto& [base, group] : out.by_base) {
                used.insert(base);
            }
            for (auto& [base, group] : out.by_base) {
                std::set<std::string_view> spelled;
                for (auto* fi : group) {
                    spelled.insert(name_of(a, fi->field));
                }
                if (spelled.size() > 1 && !out.bad) {
                    out.bad = LocError{group.back()->field, std::source_location::current(),
                                       std::format("fields {} and {} both have the name {} in a {}", *spelled.begin(), *spelled.rbegin(), base, form)};
                }
                if (group.size() == 1) {
                    continue;
                }
                // 腕の名前を、違いが付くまで内側から足す
                std::size_t most = 0;
                for (auto* fi : group) {
                    most = std::max(most, fi->labels.size());
                }
                for (std::size_t n = 1; n <= std::max<std::size_t>(most, 1); n++) {
                    std::set<std::string> ids;
                    for (auto* fi : group) {
                        fi->id = base;
                        for (std::size_t i = fi->labels.size() - std::min(n, fi->labels.size()); i < fi->labels.size(); i++) {
                            fi->id += "_" + fi->labels[i];
                        }
                        ids.insert(fi->id);
                    }
                    if (ids.size() == group.size() && std::ranges::none_of(ids, [&](auto& id) { return used.contains(id); })) {
                        used.insert(ids.begin(), ids.end());
                        most = 0;
                        break;
                    }
                }
                if (most != 0 && !out.bad) {
                    out.bad = LocError{group.back()->field, std::source_location::current(),
                                       std::format("the fields named {} cannot be told apart by the names of their arms", name_of(a, group.back()->field))};
                }
            }
        }

        Node<Expr> conjunction(Node<Expr> l, Node<Expr> r) {
            return !l ? r : !r ? l : builder(r).bin(BinaryOp::logical_and, l, r, builder(r).bool_type());
        }

        expected<std::vector<Arm>> arms_of(Node<ConditionalExpr> c, bool* exhaustive = nullptr) {
            // 条件の節は 1 度だけ作る。states_at が節ごとに値を持つ
            auto it = arms_made.find(c.id());
            if (it == arms_made.end()) {
                bool all = false;
                MAYBE(made, make_arms(c, &all));
                it = arms_made.emplace(c.id(), std::pair{std::move(made), all}).first;
            }
            if (exhaustive) {
                *exhaustive = it->second.second;
            }
            return it->second.first;
        }

        expected<std::vector<Arm>> make_arms(Node<ConditionalExpr> c, bool* exhaustive) {
            if (lowering::is_trial_match(a, c)) {
                return unexpect_loc_error(c, "match without a value whose arms are tried in order: a {} cannot go back when an arm fails", form);
            }
            auto shape = lowering::classify_union(lc, c, [](auto, auto) { return false; });
            Node<ConditionalExpr> chain = c;
            bool distinct = false;
            if (auto m = c.as_any<Match>()) {
                chain = lowering::lower_match(lc, m);
                if (!chain) {
                    return unexpect_loc_error(c, "cannot turn this match into conditions");
                }
                std::set<std::string> seen;
                distinct = bool(m.ref(a)->condition);
                for (auto& blk : c.ref(a)->blocks) {
                    auto cs = blk.as_any<ConditionalStatement>();
                    if (!cs || is_default_cond(a, cs.ref(a)->condition)) {
                        continue;
                    }
                    auto any = strip_paren(a, cs.ref(a)->condition).as_any<OrCond>();
                    auto conds = any ? any.ref(a)->conds : std::vector{cs.ref(a)->condition};
                    for (auto& one : conds) {
                        auto v = const_int(a, tables, strip_paren(a, one));
                        distinct = distinct && v && seen.insert(v->text()).second;
                    }
                }
            }
            std::vector<Arm> out;
            Node<Expr> before;
            auto b = builder(c);
            auto blocks = chain.ref(a)->blocks;
            bool has_default = false;
            for (std::size_t i = 0; i < blocks.size(); i++) {
                auto cs = blocks[i].as_any<ConditionalStatement>();
                const bool is_default = !cs || is_default_cond(a, cs.ref(a)->condition);
                Node<Expr> cond = is_default ? Node<Expr>{} : cs.ref(a)->condition;
                has_default = has_default || is_default;
                std::string label = i < shape.arms.size() ? shape.arms[i].label : "";
                label = label == ".." || label.empty() ? "else" : snake("x" + label).substr(1);
                while (label.starts_with('_')) {
                    label.erase(0, 1);
                }
                Node<Expr> mine = cond;
                if (before && (is_default || !distinct)) {
                    mine = conjunction(b.not_(before, b.bool_type()), cond);
                }
                out.push_back({blocks[i].ref(a)->body, mine, label});
                if (cond) {
                    before = b.join(BinaryOp::logical_or, before, cond, b.bool_type());
                }
            }
            if (exhaustive) {
                auto m = c.as_any<Match>();
                *exhaustive = has_default || (m && lowering::is_exhaustive(lc, m));
            }
            return out;
        }
        template <class Id>
        expected<void> scan(Fields& out, Node<Body> b, Node<Expr> guard, std::vector<std::string>& labels, std::uint32_t branch, std::size_t branch_arms, bool exhaustive, Id&& id) {
            if (!b) {
                return {};
            }
            for (auto s : std::vector(b.ref(a)->statements)) {
                if (auto f = s.as_any<Field>()) {
                    if (!is_layout_field(a, f) || f.ref(a)->type.as_any<StructUnionType>()) {
                        continue;
                    }
                    auto name = name_of(a, f);
                    auto made = name.empty() ? std::string() : id(name);
                    out.fields.push_back(FieldInfo{f, made, made, guard, labels, branch, branch_arms, exhaustive});
                }
                else if (auto c = s.as_any<ConditionalExpr>()) {
                    bool all = false;
                    MAYBE(list, arms_of(c, &all));
                    for (auto& arm : list) {
                        labels.push_back(arm.label);
                        MAYBE_VOID(ok, scan(out, arm.body, conjunction(guard, arm.condition), labels, c.id(), list.size(), all, id));
                        labels.pop_back();
                    }
                }
            }
            return {};
        }
        std::map<std::uint32_t, Node<Format>> owners;
        Node<Format> owner_of(Node<Field> f) {
            if (owners.empty()) {
                std::vector<Node<Format>> all;
                each_node<Format>(a, [&](Node<Format> x) { all.push_back(x); });
                auto walk = [&](auto&& self, Node<Format> owner, Node<Body> b) -> void {
                    if (!b) {
                        return;
                    }
                    for (auto& s : b.ref(a)->statements) {
                        if (auto g = s.as_any<Field>()) {
                            owners[g.id()] = owner;
                        }
                        else if (auto c = s.as_any<ConditionalExpr>()) {
                            for (auto& blk : c.ref(a)->blocks) {
                                self(self, owner, blk.ref(a)->body);
                            }
                        }
                    }
                };
                for (auto x : all) {
                    walk(walk, x, x.ref(a)->body);
                }
            }
            auto it = owners.find(f.id());
            return it == owners.end() ? Node<Format>{} : it->second;
        }
        // `f :u8(3)` の 3 と f の値を比べる条件。f の値は、返す placeholder に置き換えて書く。
        struct Predicate {
            Node<VariableDefinition> placeholder;
            Node<Expr> condition;
        };
        expected<Predicate> expected_value(Node<Field> f, Node<Type> t, Node<Expr> want) {
            auto placeholder = a.make<VariableDefinition>(f.ref(a).loc());
            auto ident = a.make<Ident>(f.ref(a).loc());
            ident->identifier = "_";
            placeholder->name = ident;
            auto ref = a.make<Reference>(f.ref(a).loc());
            ref->name = ident;
            ref->type = t;
            tables.table<Resolution>().set(ident, Resolution{placeholder});
            auto pred = lowering::branch_predicate(lc, ref, want);
            if (!pred) {
                return unexpect_loc_error(f, "the value of this field cannot be compared");
            }
            return Predicate{placeholder, pred};
        }
    };

    // fn を呼ぶ所に 1 つの式として展開する。Impl が持つ物:
    //   expr(Node<Expr>)、condition(Node<Expr>)                     式を書く
    //   as_int(Val)                                                 整数にする
    //   wrapped(Val, bits, is_signed) (Val と同じ namespace の関数)  型の幅で回す
    //   choose(Val cond, Val x, Val y, NodeAny at)                  cond ? x : y
    template <class Impl, ExprValue Val>
    struct FnInline : Scope {
        std::vector<Node<Function>> calling;
        std::vector<std::string>* fn_ok = nullptr;  // 今の fn が失敗しない条件
        std::vector<Val> fn_path;
        std::vector<std::string> receivers{""};
        std::map<std::uint32_t, Val> replaced;  // fn の引数と、中の変数
        std::set<std::uint32_t> implicit_open;
        std::map<std::uint32_t, std::set<std::uint32_t>> safe;

        using Scope::Scope;

        Impl& self() {
            return static_cast<Impl&>(*this);
        }

        static Val always(bool b) {
            return Val::truth(b ? "true" : "false", prec_atom);
        }
        static Val nothing() {
            return Val{"0", Val::K::none};
        }

        struct Rest {
            Node<Body> body;
            std::size_t index = 0;
        };

        expected<Val> run(Node<Function> fn, std::vector<Rest> rest, bool is_bool) {
            for (;;) {
                if (rest.empty()) {
                    if (is_bool) {
                        return unexpect_loc_error(fn, "fn {} may end without returning a value", name_of(a, fn));
                    }
                    return nothing();
                }
                auto& top = rest.back();
                if (!top.body || top.index >= top.body.ref(a)->statements.size()) {
                    rest.pop_back();
                    continue;
                }
                auto s = top.body.ref(a)->statements[top.index++];
                if (auto c = s.template as_any<ConditionalExpr>()) {
                    MAYBE(list, arms_of_fn(c));
                    MAYBE_VOID(ok, fn_reads(fn, c));
                    auto out = Val{"", Val::K::none};
                    std::vector<std::pair<Val, Val>> values;
                    auto none = always(true);
                    bool closed = false;
                    for (auto& [cond, body] : list) {
                        auto here = always(true);
                        if (cond) {
                            MAYBE(one, self().condition(cond));
                            here = one;
                        }
                        fn_path.push_back(both(none, here));
                        auto inner = rest;
                        inner.push_back({body, 0});
                        auto v = run(fn, std::move(inner), is_bool);
                        fn_path.pop_back();
                        if (!v) {
                            return v;
                        }
                        values.push_back({here, *v});
                        if (!cond) {
                            closed = true;
                            break;
                        }
                        none = both(none, not_(here));
                    }
                    if (!closed) {
                        fn_path.push_back(none);
                        auto v = run(fn, rest, is_bool);
                        fn_path.pop_back();
                        if (!v) {
                            return v;
                        }
                        out = *v;
                    }
                    for (auto it = values.rbegin(); it != values.rend(); ++it) {
                        MAYBE(v, self().choose(it->first, it->second, out, s));
                        out = v;
                    }
                    return out;
                }
                if (s.template as_any<Loop>() || s.template as_any<RangeLoop>()) {
                    return unexpect_loc_error(s, "fn {} has a loop, and an expression of a {} cannot repeat", name_of(a, fn), form);
                }
                if (s.template as_any<Assign>()) {
                    return unexpect_loc_error(s, "fn {} assigns to a variable, and a value of a {} cannot change", name_of(a, fn), form);
                }
                MAYBE_VOID(ok, fn_reads(fn, s));
                if (auto ret = s.template as_any<Return>()) {
                    if (!ret.ref(a)->expr) {
                        return nothing();
                    }
                    return self().expr(ret.ref(a)->expr);
                }
                if (auto def = s.template as_any<VariableDefinition>()) {
                    if (is_reassigned(def)) {
                        return unexpect_loc_error(s, "fn {} assigns to a variable, and a value of a {} cannot change", name_of(a, fn), form);
                    }
                    MAYBE(v, self().expr(def.ref(a)->value));
                    replaced[def.id()] = v;
                    continue;
                }
                if (auto as = s.template as_any<Assert>()) {
                    MAYBE(cond, self().condition(as.ref(a)->expr));
                    if (is_bool) {
                        MAYBE(v, run(fn, rest, is_bool));
                        return both(cond, v);
                    }
                    must_hold(cond);
                    continue;
                }
                if (s.template as_any<ExplicitError>()) {
                    must_hold(always(false));
                    return nothing();
                }
                if (s.template as_any<Metadata>()) {
                    continue;
                }
                return unexpect_loc_error(s, "{} in a fn cannot be written as an expression of a {}", kind_text(s.type()), form);
            }
        }

        // 今の fn の、今の道で cond が要る。
        void must_hold(const Val& cond) {
            auto v = cond;
            for (auto it = fn_path.rbegin(); it != fn_path.rend(); ++it) {
                v = either(not_(*it), v);
            }
            if (fn_ok && v.text != "true") {
                fn_ok->push_back(v.text);
            }
        }

        expected<std::vector<std::pair<Node<Expr>, Node<Body>>>> arms_of_fn(Node<ConditionalExpr> c) {
            if (lowering::is_trial_match(a, c)) {
                return unexpect_loc_error(c, "match without a value whose arms are tried in order");
            }
            if (auto m = c.template as_any<Match>()) {
                c = lowering::lower_match(lc, m);
                if (!c) {
                    return unexpect_loc_error(m, "cannot turn this match into conditions");
                }
            }
            std::vector<std::pair<Node<Expr>, Node<Body>>> out;
            for (auto& blk : c.ref(a)->blocks) {
                auto cs = blk.template as_any<ConditionalStatement>();
                const bool is_default = !cs || is_default_cond(a, cs.ref(a)->condition);
                out.push_back({is_default ? Node<Expr>{} : cs.ref(a)->condition, blk.ref(a)->body});
            }
            return out;
        }

        // 値と、失敗しない条件 (空ならいつも失敗しない)。
        struct Result {
            Val value;
            std::string ok;
        };

        expected<Result> evaluate(Node<Function> fn, const std::string& prefix, const std::vector<Val>& args, NodeAny at) {
            if (std::ranges::find(calling, fn) != calling.end()) {
                return unexpect_loc_error(at, "fn {} calls itself, and an expression of a {} cannot repeat", name_of(a, fn), form);
            }
            if (method_owner(a, tables, fn)) {
                MAYBE_VOID(ok, check_method(a, tables, fn));
            }
            else {
                MAYBE_VOID(ok, check_plain_function(a, tables, fn));
            }
            auto saved = std::pair{replaced, receivers};
            for (std::size_t i = 0; i < args.size(); i++) {
                auto t = fn.ref(a)->parameters[i].ref(a)->type;
                auto v = args[i];
                if (auto [bits, is_signed] = int_width(t); bits && !bare(t).template as_any<EnumType>()) {
                    v = wrapped(self().as_int(v), compute_width(bits), is_signed);
                }
                replaced[fn.ref(a)->parameters[i].id()] = v;
            }
            std::vector<std::string> ok;
            auto* outer_ok = std::exchange(fn_ok, &ok);
            auto outer_path = std::exchange(fn_path, {});
            receivers.push_back(prefix);
            calling.push_back(fn);
            auto rt = result_type(a, fn);
            auto v = run(fn, {{fn.ref(a)->body, 0}}, rt && bare(rt).template as_any<BoolType>());
            calling.pop_back();
            fn_ok = outer_ok;
            fn_path = outer_path;
            std::tie(replaced, receivers) = std::move(saved);
            if (!v) {
                return unexpect(std::move(v.error()));
            }
            if (rt) {
                if (auto [bits, is_signed] = int_width(rt); bits && v->k != Val::K::none && !bare(rt).template as_any<EnumType>()) {
                    *v = wrapped(self().as_int(*v), compute_width(bits), is_signed);
                }
            }
            std::string all;
            for (auto& one : ok) {
                all += (all.empty() ? "" : " and ") + (ok.size() > 1 && one.contains(" or ") ? "(" + one + ")" : one);
            }
            return Result{*v, all};
        }

        struct Callee {
            Node<Function> fn;
            std::string prefix;
            std::vector<Val> args;
        };

        expected<Callee> callee(Node<Call> c) {
            Callee out;
            out.fn = callee_fn(a, tables, c);
            if (!out.fn) {
                auto m = callee_method(a, tables, c);
                if (!m) {
                    return unexpect_loc_error(c, "call of something that is not a fn: {}", unparse_node(a, c));
                }
                out.fn = m->fn;
                out.prefix = receivers.back();
                if (m->base && !strip_paren(a, m->base).template as_any<Self>()) {
                    // 整数に直す fn の受け手は、表を引くとその呼び出し自身に戻る
                    auto base = strip_paren(a, m->base);
                    const bool fresh = implicit_open.insert(base.id()).second;
                    auto b = self().expr(base);
                    if (fresh) {
                        implicit_open.erase(base.id());
                    }
                    if (!b) {
                        return unexpect(std::move(b.error()));
                    }
                    out.prefix = place(*b, prec_atom) + ".";
                }
            }
            auto args = c.ref(a)->arguments;
            const auto n = args ? args.ref(a)->arguments.size() : 0;
            if (n != out.fn.ref(a)->parameters.size()) {
                return unexpect_loc_error(c, "{} takes {} argument(s), called with {}", name_of(a, out.fn), out.fn.ref(a)->parameters.size(), n);
            }
            for (std::size_t i = 0; i < n; i++) {
                MAYBE(v, self().expr(args.ref(a)->arguments[i].ref(a)->value));
                out.args.push_back(v);
            }
            return out;
        }

        expected<Val> call(Node<Call> c) {
            MAYBE(to, callee(c));
            MAYBE(r, evaluate(to.fn, to.prefix, to.args, c));
            if (r.value.k == Val::K::none) {
                return unexpect_loc_error(c, "fn {} does not give a value", name_of(a, to.fn));
            }
            return r.value;
        }

        // ---- ReadChecks の口 ----

        struct FnSink {
            Impl& p;
            expected<void> emit_statement(Node<Statement> s) {
                MAYBE(v, p.condition(s.template as_any<Assert>().ref(p.a)->expr));
                p.must_hold(v);
                return {};
            }
            Node<Expr> float_fits(Node<Expr>, Node<Type>) {
                return nullref;
            }
            Node<Expr> member_is_present(Node<Expr> e) {
                return p.present(e);
            }
            expected<void> failing_call(Node<Call> c, Node<Expr> skip) {
                return p.failing_call(c, skip, [&](Val v) { p.must_hold(v); return expected<void>{}; });
            }
        };

        expected<void> fn_reads(Node<Function> fn, NodeAny n) {
            auto it = safe.find(fn.id());
            if (it == safe.end()) {
                it = safe.emplace(fn.id(), codec::safe_reads(a, tables, fn)).first;
            }
            FnSink sink{self()};
            std::set<std::uint32_t> once;
            codec::ReadChecks<FnSink> checks{a, tables, sink, true, true, once, nullptr, &it->second};
            if (auto c = n.template as_any<ConditionalExpr>()) {
                if (auto m = c.template as_any<Match>()) {
                    c = lowering::lower_match(lc, m);
                }
                return checks.check_conditions(c);
            }
            return checks.check_reads(n);
        }

        Node<Expr> present(Node<Expr> e) {
            auto av = a.make<Available>(e.ref(a).loc());
            av->target = e;
            av->type = builder(e).bool_type();
            return av;
        }

        template <class F>
        expected<void> failing_call(Node<Call> c, Node<Expr> skip, F&& place_check) {
            MAYBE(to, callee(c));
            MAYBE(r, evaluate(to.fn, to.prefix, to.args, c));
            if (r.ok.empty()) {
                return {};
            }
            auto ok = Val::truth(r.ok, r.ok.contains(" or ") || r.ok.contains(" and ") || r.ok.starts_with("not ") ? prec_or : prec_compare);
            if (skip) {
                MAYBE(s, self().condition(skip));
                ok = either(s, ok);
            }
            return place_check(ok);
        }
    };


    // format の中の `return` は、後ろの全部を読まない事なので、後ろを return しない側の腕に移す。
    //   if c:                if c:
    //       x                    x
    //       return     →     else:
    //   y                        y
    // return しない腕が 2 つ以上あると、後ろを 2 度書く事になるので移さない (statement が断る)。
    inline void move_after_return(Arena& a, Node<Body> b) {
        if (!b) {
            return;
        }
        for (std::size_t i = 0; i < b.ref(a)->statements.size(); i++) {
            auto is_return = [&](Node<Statement> s) {
                auto ret = s.as_any<Return>();
                return ret && !ret.ref(a)->expr;
            };
            auto s = b.ref(a)->statements[i];
            if (is_return(s)) {
                b.ref(a)->statements.resize(i);
                return;
            }
            auto c = s.as_any<ConditionalExpr>();
            if (!c || lowering::is_trial_match(a, c)) {
                continue;
            }
            bool has_default = false, returns = false;
            std::vector<Node<Body>> open;
            for (auto& blk : c.ref(a)->blocks) {
                auto cs = blk.as_any<ConditionalStatement>();
                has_default = has_default || !cs || is_default_cond(a, cs.ref(a)->condition);
                auto& inner = blk.ref(a)->body.ref(a)->statements;
                if (!inner.empty() && is_return(inner.back())) {
                    returns = true;
                }
                else {
                    open.push_back(blk.ref(a)->body);
                }
            }
            if (!returns || open.size() + !has_default > 1 || (!has_default && !c.as_any<If>())) {
                continue;
            }
            auto& all = b.ref(a)->statements;
            std::vector<Node<Statement>> rest(all.begin() + std::ptrdiff_t(i) + 1, all.end());
            all.resize(i + 1);
            if (!has_default) {
                auto arm = a.make<BodyStatement>(c.ref(a).loc());
                arm->belong = c;
                arm->body = a.make<Body>(c.ref(a).loc());
                c.ref(a)->blocks.push_back(arm);
                open.push_back(arm->body);
            }
            if (!open.empty()) {
                auto& to = open[0].ref(a)->statements;
                to.insert(to.end(), rest.begin(), rest.end());
            }
            break;
        }
        // 腕の中の return も、腕の後ろに何も残っていない時だけ動かせる
        auto last = b.ref(a)->statements.empty() ? Node<ConditionalExpr>{} : b.ref(a)->statements.back().as_any<ConditionalExpr>();
        if (last) {
            for (auto& blk : std::vector(last.ref(a)->blocks)) {
                move_after_return(a, blk.ref(a)->body);
            }
        }
    }
    // 入口にする format。
    struct Root {
        Node<Format> format;
        std::string how;
    };

    inline expected<Root> choose_root(Arena& a, SideTables& tables, Node<Module> module, std::string_view flag, std::string_view form, std::string_view key) {
        std::vector<Node<Format>> all;
        std::string wanted(flag);
        std::string how = "--root";
        for (auto& s : module.ref(a)->statements) {
            if (auto f = s.as_any<Format>()) {
                all.push_back(f);
            }
            if (auto m = s.as_any<Metadata>(); m && m.ref(a)->name == key && flag.empty()) {
                auto args = m.ref(a)->arguments;
                auto lit = args && args.ref(a)->arguments.size() == 1 ? strip_paren(a, args.ref(a)->arguments[0].ref(a)->value).as_any<StrLiteral>() : Node<StrLiteral>{};
                if (!lit || !futils::base64::decode(lit.ref(a)->binary_value, wanted)) {
                    return unexpect_loc_error(m, "{} takes the name of a format as a string", key);
                }
                how = key;
            }
        }
        if (all.empty()) {
            return unexpect_loc_error(module, "no format to read: a {} needs one", form);
        }
        if (!wanted.empty()) {
            Node<Format> found;
            each_node<Format>(a, [&](Node<Format> f) {
                if (name_of(a, f) == wanted && (!found || std::ranges::find(all, f) != all.end())) {
                    found = f;
                }
            });
            if (!found) {
                // the Web Playground keeps the option root when the source changes
                return unexpect_loc_error(module, "{}: there is no format {}{}", how, wanted, how == "--root" ? " (leave root empty to read the default format)" : "");
            }
            return Root{found, std::format("chosen by {}", how)};
        }
        auto last = all.back();
        for (auto f : all) {
            if (f == last) {
                continue;
            }
            lowering::Context lc{a, tables};
            if (lowering::decode_reaches(lc, f, last)) {
                return unexpect_loc_error(last, "{}, the last format of the file, is a part of {}; choose the format to read with --root or {}", name_of(a, last), name_of(a, f), key);
            }
        }
        return Root{last, "the last format of the file"};
    }
    // 入口の前に木を整える。返すのは全部の format。
    inline std::vector<Node<Format>> prepare(Arena& a, SideTables& tables, Node<Module> n) {
        std::vector<Node<Module>> modules{n};
        each_node<Import>(a, [&](Node<Import> imp) {
            if (auto* res = tables.table<ImportResolution>().get(imp); res && res->module && std::ranges::find(modules, res->module) == modules.end()) {
                modules.push_back(res->module);
            }
        });
        for (auto m : modules) {
            lowering::Context lc{a, tables};
            lowering::pick_implicit_ints(lc, m);
            auto top = a.make<Body>(m.ref(a).loc());
            top->statements = m.ref(a)->statements;
            name_inline_formats(a, top, "");
        }
        std::vector<Node<Format>> formats;
        each_node<Format>(a, [&](Node<Format> f) { formats.push_back(f); });
        for (auto f : formats) {
            move_after_return(a, f.ref(a)->body);
        }
        return formats;
    }
}  // namespace brgen::nast::backend::declarative
