/*license*/
#pragma once
#include "function.hpp"
#include "../node/build.h"
#include "../node/util.h"
#include "../parse/unparse.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// fn の中の読みのうち、失敗しないと分かる物を集める。範囲の外の添字と、値に無い分岐の field は
// fn の失敗になる (ADR 0057) が、守られた読みまで検査すると、失敗しない fn の形が変わるため。
//
// 本体を上から順に見て、その場所で成り立つ事を持って回る:
//   Bound    `i + 2 < xs.length`。loop の条件、if、&& / || / 三項、bool を返す fn の検査から
//   Holds    条件そのもの。腕と同じ条件の中なら、その腕の field は在る
//   Present  available(x)
// 事は式の綴りで持つ。式に出てくる名前に代入したら、その事は捨てる。分からない物は「安全でない」
// 側に倒すので、足りない規則は検査が増えるだけで、間違った読みは通さない。
//
// 分岐の field については、decode した値について言う。手で組んだ値で腕が無い時は、encode が断る。

namespace brgen::nast::backend::codec {

    struct SafeReads {
        Arena& a;
        SideTables& tables;
        std::set<std::uint32_t> safe = {};
        std::set<std::uint32_t> unsafe = {};  // 同じ node を 2 か所から見ることがある

        struct Fact {
            enum class Kind : std::uint8_t { bound, holds, present } kind;
            std::string text;         // bound: 添字の根 (定数だけなら空)、holds: 条件、present: field
            std::uint64_t plus = 0;   // bound: 根に足す定数
            std::string array = {};   // bound: 配列
            bool polarity = true;     // holds
            std::set<std::string> names = {};
        };
        using Facts = std::vector<Fact>;

        std::set<std::string> locals = {};

        void run(Node<Function> fn) {
            if (!fn) {
                return;
            }
            for (auto& prm : fn.ref(a)->parameters) {
                locals.insert(std::string(name_of(a, prm)));
            }
            visit_all(a, fn.ref(a)->body, [&](NodeAny n) {
                if (auto v = n.as_any<VariableDefinition>()) {
                    locals.insert(std::string(name_of(a, v)));
                }
            });
            bool mixed = false;  // 同じ綴りの局所変数と field。綴りでは見分けられない
            visit_all(a, fn.ref(a)->body, [&](NodeAny n) {
                auto name = own_member(n);
                mixed = mixed || (name && locals.contains(*name));
            });
            if (mixed) {
                return;
            }
            body(fn.ref(a)->body, {});
            for (auto id : unsafe) {
                safe.erase(id);
            }
        }

        void mark(NodeAny n, bool ok) {
            (ok ? safe : unsafe).insert(n.id());
        }

        std::string text_of(Node<Expr> e) {
            return unparse_node(a, strip_paren(a, e));
        }

        static void names_in(std::string_view s, std::set<std::string>& out) {
            std::string cur;
            for (std::size_t i = 0; i <= s.size(); i++) {
                char ch = i < s.size() ? s[i] : ' ';
                if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_') {
                    cur += ch;
                }
                else if (!cur.empty()) {
                    out.insert(std::exchange(cur, {}));
                }
            }
        }

        void add(Facts& to, Fact f) {
            names_in(f.text, f.names);
            names_in(f.array, f.names);
            to.push_back(std::move(f));
        }

        static void drop(Facts& facts, const std::set<std::string>& names) {
            std::erase_if(facts, [&](const Fact& f) {
                return std::any_of(names.begin(), names.end(), [&](auto& n) { return f.names.contains(n); });
            });
        }

        // e を「根 + 定数」に分ける。
        struct Place {
            std::string root;
            std::uint64_t plus = 0;
        };
        Place place(Node<Expr> e) {
            e = strip_paren(a, e);
            if (auto n = const_uint(a, tables, e)) {
                return {"", *n};
            }
            if (auto bin = e.as_any<Binary>(); bin && bin.ref(a)->op == BinaryOp::add) {
                for (bool right : {true, false}) {
                    auto n = const_uint(a, tables, strip_paren(a, right ? bin.ref(a)->right : bin.ref(a)->left));
                    if (n && *n < (1u << 16)) {
                        return {text_of(right ? bin.ref(a)->left : bin.ref(a)->right), *n};
                    }
                }
            }
            return {text_of(e), 0};
        }

        // `xs.length` なら xs の綴り。
        std::optional<std::string> length_of(Node<Expr> e) {
            auto m = strip_paren(a, e).as_any<MemberAccess>();
            if (!m || ident_text(a, m.ref(a)->member) != "length") {
                return std::nullopt;
            }
            auto base = m.ref(a)->base;
            auto t = base && base.ref(a)->type ? strip_wrappers(a, base.ref(a)->type) : Node<Type>{};
            return t && t.as_any<ArrayType>() ? std::optional(text_of(base)) : std::nullopt;
        }

        // l < r が成り立つ。
        void less(Facts& to, Node<Expr> l, Node<Expr> r) {
            if (auto arr = length_of(r)) {
                auto p = place(l);
                add(to, Fact{.kind = Fact::Kind::bound, .text = p.root, .plus = p.plus, .array = *arr});
            }
        }
        // xs.length が n 以上。
        void at_least(Facts& to, Node<Expr> len, std::optional<std::uint64_t> n) {
            if (auto arr = length_of(len); arr && n && *n > 0) {
                add(to, Fact{.kind = Fact::Kind::bound, .text = "", .plus = *n - 1, .array = *arr});
            }
        }

        // cond が真 (is が偽なら偽) の時に成り立つ事を足す。
        void learn(Facts& to, Node<Expr> cond, bool is) {
            cond = strip_paren(a, cond);
            if (!cond || is_default_cond(a, cond)) {
                return;
            }
            if (auto u = cond.as_any<Unary>(); u && u.ref(a)->op == UnaryOp::not_) {
                return learn(to, u.ref(a)->target, !is);
            }
            if (auto av = cond.as_any<Available>()) {
                if (is) {
                    add(to, Fact{.kind = Fact::Kind::present, .text = text_of(av.ref(a)->target)});
                }
                return;
            }
            auto bin = cond.as_any<Binary>();
            if (!bin) {
                return;
            }
            auto l = bin.ref(a)->left;
            auto r = bin.ref(a)->right;
            auto op = bin.ref(a)->op;
            add(to, Fact{.kind = Fact::Kind::holds, .text = text_of(cond), .polarity = is});
            if (op == (is ? BinaryOp::logical_and : BinaryOp::logical_or)) {
                learn(to, l, is);
                learn(to, r, is);
                return;
            }
            if (!is) {
                switch (op) {
                    case BinaryOp::less: op = BinaryOp::grater_or_eq; break;
                    case BinaryOp::less_or_eq: op = BinaryOp::grater; break;
                    case BinaryOp::grater: op = BinaryOp::less_or_eq; break;
                    case BinaryOp::grater_or_eq: op = BinaryOp::less; break;
                    case BinaryOp::equal: op = BinaryOp::not_equal; break;
                    case BinaryOp::not_equal: op = BinaryOp::equal; break;
                    default: return;
                }
            }
            auto num = [&](Node<Expr> e) { return const_uint(a, tables, strip_paren(a, e)); };
            switch (op) {
                case BinaryOp::less: less(to, l, r); break;
                case BinaryOp::grater: less(to, r, l); break;
                case BinaryOp::less_or_eq: at_least(to, r, num(l)); break;
                case BinaryOp::grater_or_eq: at_least(to, l, num(r)); break;
                case BinaryOp::equal:
                    at_least(to, l, num(r));
                    at_least(to, r, num(l));
                    break;
                case BinaryOp::not_equal:
                    if (num(r) == 0) {
                        at_least(to, l, 1);
                    }
                    if (num(l) == 0) {
                        at_least(to, r, 1);
                    }
                    break;
                default: break;
            }
        }

        bool in_range(const Facts& facts, Node<Index> ix) {
            auto index = ix.ref(a)->index;
            auto arr = text_of(ix.ref(a)->base);
            auto p = place(index);
            auto bound = [&](auto&& ok) {
                return std::any_of(facts.begin(), facts.end(), [&](const Fact& f) {
                    return f.kind == Fact::Kind::bound && f.array == arr && f.text == p.root && ok(f.plus);
                });
            };
            if (p.root.empty()) {
                return bound([&](std::uint64_t n) { return p.plus <= n; });
            }
            auto it = index.ref(a)->type ? strip_wrappers(a, index.ref(a)->type).as_any<IntType>() : Node<IntType>{};
            if (!it || it.ref(a)->is_signed) {
                return false;  // 負かもしれない
            }
            if (bound([&](std::uint64_t n) { return p.plus == n; })) {
                return true;
            }
            // i + 1 を i + 2 から言えるのは、i + 2 が桁あふれしていない時だけ。
            return it.ref(a)->bit_size == 64 && bound([](std::uint64_t n) { return n == 0; }) && bound([&](std::uint64_t n) { return p.plus <= n; });
        }

        // 自分の field を指す式 (`x` も木では self の field になっている) なら、その名前。
        std::optional<std::string> own_member(NodeAny n) {
            auto m = n.as_any<MemberAccess>();
            return m && strip_paren(a, m.ref(a)->base).as_any<Self>() ? std::optional(std::string(ident_text(a, m.ref(a)->member))) : std::nullopt;
        }

        Node<UnionType> union_of(Node<Expr> e) {
            return e.ref(a)->type ? strip_wrappers(a, e.ref(a)->type).as_any<UnionType>() : Node<UnionType>{};
        }

        bool has_field(Node<UnionCandidate> cand) {
            auto f = cand.ref(a)->field;
            return f && !strip_wrappers(a, f.ref(a)->type).as_any<UnionType>();
        }

        // match の腕が、主語の取りうる値を全部尽くし、どの腕も field を持つ。
        bool exhaustive(Node<UnionType> u) {
            auto subject = u.ref(a)->cond;
            auto it = subject && subject.ref(a)->type ? strip_wrappers(a, subject.ref(a)->type).as_any<IntType>() : Node<IntType>{};
            if (!it || it.ref(a)->is_signed || it.ref(a)->bit_size > 16) {
                return false;
            }
            std::vector<bool> seen(std::size_t(1) << it.ref(a)->bit_size);
            auto cover = [&](auto& self, Node<Expr> e) -> void {
                e = strip_paren(a, e);
                if (auto n = const_uint(a, tables, e)) {
                    if (*n < seen.size()) {
                        seen[*n] = true;
                    }
                }
                else if (auto r = e.as_any<Range>()) {
                    auto from = r.ref(a)->start ? const_uint(a, tables, r.ref(a)->start) : std::optional<std::uint64_t>{0};
                    auto to = r.ref(a)->end ? const_uint(a, tables, r.ref(a)->end) : std::optional<std::uint64_t>{seen.size()};
                    if (from && to) {
                        auto end = std::min<std::uint64_t>(seen.size(), *to + (r.ref(a)->end && r.ref(a)->op == BinaryOp::range_inclusive ? 1 : 0));
                        for (auto i = *from; i < end; i++) {
                            seen[i] = true;
                        }
                    }
                }
                else if (auto b = e.as_any<Binary>(); b && b.ref(a)->op == BinaryOp::comma) {
                    self(self, b.ref(a)->left);
                    self(self, b.ref(a)->right);
                }
            };
            for (auto& cand : u.ref(a)->candidates) {
                if (!has_field(cand)) {
                    return false;
                }
                cover(cover, cand.ref(a)->cond);
            }
            return std::all_of(seen.begin(), seen.end(), [](bool b) { return b; });
        }

        // if の腕の条件が、今成り立つ事と同じ。
        bool in_arm(const Facts& facts, Node<UnionType> u) {
            auto holds = [&](Node<Expr> cond, bool is) {
                auto text = text_of(cond);
                return std::any_of(facts.begin(), facts.end(), [&](const Fact& f) { return f.kind == Fact::Kind::holds && f.text == text && f.polarity == is; });
            };
            for (auto& cand : u.ref(a)->candidates) {
                auto cond = cand.ref(a)->cond;
                const bool otherwise = is_default_cond(a, cond);
                if (!otherwise) {
                    std::set<std::string> names;
                    names_in(text_of(cond), names);
                    if (std::any_of(names.begin(), names.end(), [&](auto& n) { return locals.contains(n); })) {
                        return false;  // fn の中では別の物を指す
                    }
                }
                if (otherwise || holds(cond, true)) {
                    return has_field(cand);
                }
                if (!holds(cond, false)) {
                    return false;
                }
            }
            return false;
        }

        bool is_present(const Facts& facts, Node<Expr> e) {
            auto u = union_of(e);
            if (!u) {
                return false;
            }
            auto text = text_of(e);
            if (std::any_of(facts.begin(), facts.end(), [&](const Fact& f) { return f.kind == Fact::Kind::present && f.text == text; })) {
                return true;
            }
            if (u.ref(a)->cond) {
                return exhaustive(u);
            }
            return (e.as_any<Reference>() || own_member(e)) && in_arm(facts, u);  // 自分の field だけ。他の値の条件は綴りが違う
        }

        // 代入先の根から辿った名前。添字の式は含めない。
        void assigned_names(Node<Expr> to, std::set<std::string>& out) {
            for (;;) {
                to = strip_paren(a, to);
                if (auto m = to.as_any<MemberAccess>()) {
                    out.insert(std::string(ident_text(a, m.ref(a)->member)));
                    to = m.ref(a)->base;
                }
                else if (auto ix = to.as_any<Index>()) {
                    to = ix.ref(a)->base;
                }
                else {
                    names_in(unparse_node(a, to), out);
                    return;
                }
            }
        }

        // n の中で書き換わる名前。fn の呼び出しは、引数の配列の要素を書くことがある。
        std::set<std::string> written(NodeAny n) {
            std::set<std::string> out;
            visit_all(a, n, [&](NodeAny x) {
                if (auto as = x.as_any<Assign>()) {
                    assigned_names(as.ref(a)->assignee, out);
                }
                else if (auto bin = x.as_any<Binary>(); bin && is_assign_op(bin.ref(a)->op)) {
                    assigned_names(bin.ref(a)->left, out);
                }
                else if (auto v = x.as_any<VariableDefinition>()) {
                    out.insert(std::string(name_of(a, v)));
                }
                else if (auto c = x.as_any<Call>()) {
                    std::set<std::uint32_t> open;
                    if (writes_outside(called(c), open)) {
                        if (auto args = c.ref(a)->arguments.ref(a)) {
                            for (auto& arg : args->arguments) {
                                names_in(unparse_node(a, arg.ref(a)->value), out);
                            }
                        }
                        names_in(unparse_node(a, c.ref(a)->callee), out);
                    }
                }
            });
            return out;
        }

        Node<Function> called(Node<Call> c) {
            if (auto fn = callee_fn(a, tables, c)) {
                return fn;
            }
            auto m = callee_method(a, tables, c);
            return m ? m->fn : Node<Function>{};
        }

        // fn が、自分の局所変数の外へ書くか。
        bool writes_outside(Node<Function> fn, std::set<std::uint32_t>& open) {
            if (!fn || !open.insert(fn.id()).second) {
                return false;
            }
            std::set<std::string> own;
            visit_all(a, fn.ref(a)->body, [&](NodeAny n) {
                if (auto v = n.as_any<VariableDefinition>()) {
                    own.insert(std::string(name_of(a, v)));
                }
            });
            bool out = false;
            visit_all(a, fn.ref(a)->body, [&](NodeAny n) {
                if (auto as = n.as_any<Assign>()) {
                    auto root = strip_paren(a, as.ref(a)->assignee);
                    while (root.as_any<MemberAccess>() || root.as_any<Index>()) {
                        root = strip_paren(a, root.as_any<Index>() ? root.as_any<Index>().ref(a)->base : root.as_any<MemberAccess>().ref(a)->base);
                    }
                    out = out || !root.as_any<Reference>() || !own.contains(unparse_node(a, root));
                }
                else if (auto c = n.as_any<Call>()) {
                    out = out || writes_outside(called(c), open);
                }
                return !out;
            });
            return out;
        }

        // 式の中の読み。
        void read(NodeAny n, Facts facts) {
            if (!n || n.as_any<Type>() || n.as_any<Available>()) {
                return;
            }
            if (auto low = n.as_any<Expr>() ? tables.table<LoweredImplicitInt>().get(n.as_any<Expr>()) : nullptr; low && low->expr.id() != n.id() && lowering_open.insert(n.id()).second) {
                read(low->expr, facts);
                lowering_open.erase(n.id());
            }
            if (auto bin = n.as_any<Binary>(); bin && (bin.ref(a)->op == BinaryOp::logical_and || bin.ref(a)->op == BinaryOp::logical_or)) {
                read(bin.ref(a)->left, facts);
                learn(facts, bin.ref(a)->left, bin.ref(a)->op == BinaryOp::logical_and);
                read(bin.ref(a)->right, std::move(facts));
                return;
            }
            if (auto c = n.as_any<Cond>()) {
                read(c.ref(a)->cond, facts);
                auto then = facts;
                learn(then, c.ref(a)->cond, true);
                read(c.ref(a)->then, std::move(then));
                learn(facts, c.ref(a)->cond, false);
                read(c.ref(a)->els, std::move(facts));
                return;
            }
            if (auto br = n.as_any<ConditionalExpr>()) {
                branch(br, facts);
                return;
            }
            if (auto ix = n.as_any<Index>(); ix && ix.id() != append_to) {
                mark(ix, in_range(facts, ix));
            }
            if (n.as_any<Reference>() || n.as_any<MemberAccess>()) {
                mark(n, is_present(facts, n.as_any<Expr>()));
            }
            traverse(a, n, [&](NodeAny child) { read(child, facts); });
        }
        std::set<std::uint32_t> lowering_open = {};
        std::uint32_t append_to = 0;

        void branch(Node<ConditionalExpr> br, Facts& facts) {
            auto m = br.as_any<Match>();
            if (m) {
                read(m.ref(a)->condition, facts);
            }
            Facts rest = facts;
            for (auto& blk : br.ref(a)->blocks) {
                Facts in = rest;
                if (auto cs = blk.as_any<ConditionalStatement>()) {
                    auto cond = cs.ref(a)->condition;
                    read(cond, rest);
                    if (!m) {
                        learn(in, cond, true);
                        learn(rest, cond, false);
                    }
                }
                body(blk.ref(a)->body, std::move(in));
            }
            auto after = facts;
            // `if c: return ..` を過ぎたら、c は偽。
            if (br.as_any<If>() && br.ref(a)->blocks.size() == 1) {
                auto cs = br.ref(a)->blocks[0].as_any<ConditionalStatement>();
                if (cs && leaves(cs.ref(a)->body)) {
                    learn(after, cs.ref(a)->condition, false);
                }
            }
            drop(after, written(br));
            facts = std::move(after);
        }

        bool leaves(Node<Body> b) {
            if (!b || b.ref(a)->statements.empty()) {
                return false;
            }
            auto last = b.ref(a)->statements.back();
            return last.as_any<Return>() || last.as_any<Break>() || last.as_any<Continue>() || last.as_any<ExplicitError>();
        }

        void body(Node<Body> b, Facts facts) {
            if (!b) {
                return;
            }
            for (auto& s : b.ref(a)->statements) {
                statement(s, facts);
            }
        }

        void statement(Node<Statement> s, Facts& facts) {
            if (s.as_any<Function>() || s.as_any<Format>()) {
                return;
            }
            if (auto br = s.as_any<ConditionalExpr>()) {
                branch(br, facts);
                return;
            }
            if (auto loop = s.as_any<Loop>()) {
                auto r = loop.ref(a);
                if (r->init && NodeAny(r->init).id() != NodeAny(r->condition).id()) {
                    statement(r->init, facts);
                }
                std::set<std::string> names = written(r->body);
                names.merge(written(r->step));
                names.merge(written(r->condition));
                drop(facts, names);  // 2 回目からも成り立つ事だけ
                read(r->condition, facts);
                auto in = facts;
                if (r->condition) {
                    learn(in, r->condition, true);
                }
                body(r->body, std::move(in));
                read(r->step, facts);
                return;
            }
            if (auto loop = s.as_any<RangeLoop>()) {
                auto v = loop.ref(a)->binding;
                auto count = v.ref(a)->value;
                read(count, facts);
                auto names = written(loop.ref(a)->body);
                auto name = std::string(name_of(a, v));
                auto changed = names;
                names.insert(name);
                drop(facts, names);
                auto in = facts;
                // 数は始めに 1 度だけ求めるので、配列も i も本体で変わらない時だけ。
                if (auto arr = length_of(count); arr && !changed.contains(name)) {
                    Fact f{.kind = Fact::Kind::bound, .text = name, .array = *arr};
                    Facts one;
                    add(one, std::move(f));
                    drop(one, changed);
                    in.insert(in.end(), one.begin(), one.end());
                }
                body(loop.ref(a)->body, std::move(in));
                return;
            }
            auto names = written(s);
            if (s.as_any<Assign>() || s.as_any<VariableDefinition>()) {
                // 書き換えは式を読んだ後。`xs[xs.length] = v` は足す文で、読みではない。
                std::set<std::string> by_calls;
                if (auto as = s.as_any<Assign>()) {
                    auto ix = strip_paren(a, as.ref(a)->assignee).as_any<Index>();
                    if (ix && as.ref(a)->op == BinaryOp::assign && length_of(ix.ref(a)->index) == text_of(ix.ref(a)->base)) {
                        safe.insert(ix.id());
                        append_to = ix.id();
                    }
                    by_calls = written(as.ref(a)->value);
                }
                else {
                    by_calls = written(s.as_any<VariableDefinition>().ref(a)->value);
                }
                drop(facts, by_calls);
            }
            else {
                drop(facts, names);
            }
            read(s, facts);
            drop(facts, names);
            if (auto as = s.as_any<Assert>()) {
                learn(facts, as.ref(a)->expr, true);  // 偽なら fn を抜けている
                drop(facts, names);
            }
        }
    };

    inline std::set<std::uint32_t> safe_reads(Arena& a, SideTables& tables, Node<Function> fn) {
        SafeReads r{a, tables};
        r.run(fn);
        return std::move(r.safe);
    }

}  // namespace brgen::nast::backend::codec
