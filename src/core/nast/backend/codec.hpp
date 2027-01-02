/*license*/
#pragma once
#include "../lowering/union_shape.hpp"
#include "../lowering/bit_group.hpp"
#include "../lowering/field_io.hpp"
#include "../lowering/follow.hpp"
#include "../lowering/from_bytes.hpp"
#include "../lowering/match_to_if.hpp"
#include "../lowering/offset_range.hpp"
#include "../lowering/peek.hpp"
#include "../lowering/self_ref.hpp"
#include "../node/build.h"
#include "../node/error.h"
#include "../node/util.h"
#include "../parse/unparse.h"
#include "function.hpp"
#include "safe_reads.hpp"

#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <utility>

// format の Body を「読み書きの並び」として歩く、言語に依らない部分。
//
//   field ごとに lowering::bit_layout を引き、平らな群 / 分岐を跨ぐ群 /
//   1 つの値 / 配列 / 入れ子 format に振り分ける
//   分岐は if の連鎖 (match は lowering::lower_match)
//   定義と assert は並びのまま、宣言と順の指定は読み飛ばす
//
// 綴りは Derived (CRTP) が持つ。口は 2 種類:
//
//   既定のある口   scalar / array / flat_group / routed — lowering の文の形
//                  (lower_field_* / lower_bit_group_* / lower_routed_bit_*) を
//                  既定に持つ。言語が native な書き方を持っていれば上書きし、
//                  持っていない場合だけ既定に落とす (Walker::scalar を呼ぶ)
//   既定の無い口   バイトの出し入れ (acquire / declare_out / fetch_into / flush)、
//                  入れ子 format、末尾までの配列、分岐の綴り、文の綴り
//
// lowering の文の形はバッファと位置を呼ぶ側に任せている (field_io.hpp)。
// その「呼ぶ側」の仕事 (バイトを手元に揃える / 書いたバイトを出す) が
// 既定の無い口で、ここが入出力の口 (スライス / reader / append など) ごとに
// 変わる。本体を 1 つにして口ごとに展開するのは Derived の側。
//
// 数えるだけの口 (counting): encode と同じ道を歩き、書く代わりに書くはずの
// バイト数を数える (事前のサイズの API、docs/target_api.md)。lowering の文の形
// からは検査だけを残す — encode が断る値は、ここでも同じ理由で断る。
// バッファは作らないので、declare_out / declare_group_buffer / flush は呼ばない。
// 代わりに count_bytes (式の表すバイト数を足す) を呼ぶ。
//
// EBM は全部の形を IR に先に載せて言語に選ばせた。ここは形を組むのを
// 呼ばれたときまで遅らせ、どの形を使うかを口ごとに言語が決める。

namespace brgen::nast::backend::codec {

    // Loop の本当の init。`for cond:` は parse が init に条件そのもの (真偽演算子
    // なら Assert 包み) を入れる (unparse が元の綴りに戻すため、unparse.cpp の
    // loop_statement)。その形は init の無いループとして扱う。
    inline Node<Statement> loop_init(Arena& a, Node<Loop> loop) {
        auto r = loop.ref(a);
        if (!r->init || !r->condition || r->step) {
            return r->init;
        }
        if (r->init == r->condition) {
            return {};
        }
        if (auto asrt = r->init.as_any<Assert>(); asrt && asrt.ref(a)->expr == r->condition) {
            return {};
        }
        return r->init;
    }

    // enum の値が下地の型に入ること。u6 のように、対象の言語の整数より狭い型もここで断る。
    inline expected<void> enum_value_fits(Arena& a, Node<EnumMember> m, ConstInt value, Node<Type> base) {
        auto t = base ? strip_wrappers(a, base).as_any<IntType>() : Node<IntType>{};
        if (!t) {
            return {};
        }
        auto r = t.ref(a);
        if (wrap_const(value, r->bit_size, r->is_signed) != value) {
            return unexpect_loc_error(m, "enum member value {} does not fit in {}", value.text(), unparse_node(a, t));
        }
        return {};
    }

    // 浮動小数の型なら、その幅 (どの腕でも浮動小数の field なら一番広い幅)。違えば 0。
    inline std::size_t float_bits(Arena& a, Node<Type> t) {
        t = t ? strip_wrappers(a, t) : t;
        if (auto f = t.as_any<FloatType>()) {
            return f.ref(a)->bit_size;
        }
        auto u = t.as_any<UnionType>();
        if (!u) {
            return 0;
        }
        std::size_t bits = 0;
        for (auto& cand : u.ref(a)->candidates) {
            if (auto f = cand.ref(a)->field) {
                auto one = float_bits(a, f.ref(a)->type);
                if (one == 0) {
                    return 0;
                }
                bits = std::max(bits, one);
            }
        }
        return bits;
    }

    // 浮動小数の型 to への変換で、有限の値が無限大に丸まりうるか。整数で届くのは f16 だけ。
    inline bool narrows_float(Arena& a, SideTables& tables, Node<Expr> value, Node<Type> to) {
        auto bits = float_bits(a, to);
        if (bits == 0) {
            return false;
        }
        if (auto have = float_bits(a, value.ref(a)->type)) {
            return bits < have;
        }
        if (bits != 16) {
            return false;
        }
        if (auto n = const_int(a, tables, strip_paren(a, value))) {
            return n->magnitude >= 65520;
        }
        auto it = value.ref(a)->type ? strip_wrappers(a, value.ref(a)->type).as_any<IntType>() : Node<IntType>{};
        return !it || it.ref(a)->bit_size - it.ref(a)->is_signed >= 16;
    }

    // 無限大に丸まる最小の値。
    constexpr std::string_view float_end(std::size_t bits) {
        return bits == 16 ? "65520" : "3.4028235677973366e38";
    }

    // 浮動小数の値として決まる式 (from_bits(定数) と、その変換) の値。
    inline std::optional<double> const_float(Arena& a, SideTables& tables, Node<Expr> e, int depth = 0) {
        e = strip_paren(a, e);
        if (depth > 16) {
            return std::nullopt;  // 自分を指す定数
        }
        if (auto ref = e.as_any<Reference>()) {
            auto* r = tables.table<Resolution>().get(ref.ref(a)->name);
            auto def = r ? r->target.as_any<VariableDefinition>() : Node<VariableDefinition>{};
            return def && def.ref(a)->op == BinaryOp::const_assign ? const_float(a, tables, def.ref(a)->value, depth + 1) : std::nullopt;
        }
        const auto bits = e ? float_bits(a, e.ref(a)->type) : 0;
        if (auto bc = e.as_any<BitCast>(); bc && bits) {
            auto v = const_uint(a, tables, strip_paren(a, bc.ref(a)->target));
            if (!v) {
                return std::nullopt;
            }
            if (bits == 64) {
                return std::bit_cast<double>(*v);
            }
            if (bits == 32) {
                return std::bit_cast<float>(std::uint32_t(*v));
            }
            const int exponent = *v >> 10 & 0x1f;
            const double fraction = double(*v & 0x3ff);
            const double x = exponent == 0x1f ? (fraction ? std::numeric_limits<double>::quiet_NaN() : std::numeric_limits<double>::infinity())
                             : exponent       ? std::ldexp(1024 + fraction, exponent - 25)
                                              : std::ldexp(fraction, -24);
            return *v & 0x8000 ? -x : x;
        }
        if (auto c = e.as_any<Cast>(); c && bits && c.ref(a)->arguments.ref(a)->arguments.size() == 1) {
            auto value = c.ref(a)->arguments.ref(a)->arguments[0].ref(a)->value;
            auto v = const_float(a, tables, value, depth + 1);
            if (!v || !std::isfinite(*v) || bits == 64) {
                return v;
            }
            if (bits == 32) {
                return std::abs(*v) >= 0x1.ffffffp127 ? std::nullopt : std::optional<double>(float(*v));
            }
            if (std::abs(*v) >= 65520) {
                return std::nullopt;
            }
            const int exponent = *v == 0 ? -14 : std::max(std::ilogb(*v), -14);
            return std::ldexp(std::nearbyint(std::ldexp(*v, 10 - exponent)), exponent - 10);
        }
        return std::nullopt;
    }

    // 定数 value を to に変換すると範囲を超えるなら、その理由 (ADR 0058)。
    inline std::optional<std::string> const_out_of_range(Arena& a, SideTables& tables, Node<Expr> value, Node<Type> to) {
        auto bad = [&](std::string type) { return std::format("{} does not fit in {}", unparse_node(a, strip_paren(a, value)), type); };
        auto v = const_float(a, tables, value);
        if (const auto bits = float_bits(a, to)) {
            auto n = const_int(a, tables, strip_paren(a, value));
            if ((bits == 16 && n && n->magnitude >= 65520) ||
                (bits < 64 && v && std::isfinite(*v) && std::abs(*v) >= (bits == 16 ? 65520 : 0x1.ffffffp127))) {
                return bad(std::format("f{}", bits));
            }
            return std::nullopt;
        }
        auto it = strip_wrappers(a, to).as_any<IntType>();
        if (!it || !v) {
            return std::nullopt;
        }
        const bool sign = it.ref(a)->is_signed;
        const double end = std::ldexp(1.0, int(it.ref(a)->bit_size - sign));
        const double x = std::trunc(*v);
        return x < end && x >= (sign ? -end : 0) ? std::nullopt : std::optional(bad(std::format("{}{}", sign ? "i" : "u", it.ref(a)->bit_size)));
    }

    // 配列の一番内側の要素が format か。
    inline bool has_format_element(Arena& a, Node<Type> t) {
        while (auto arr = t.as_any<ArrayType>()) {
            t = strip_wrappers(a, arr.ref(a)->element_type);
        }
        auto s = t.as_any<StructType>();
        return s && s.ref(a)->base.as_any<Format>();
    }

    // 式を評価する前の検査と、失敗しうる fn の呼び出し。Walker (format の本体) と、言語の fn の
    // 出力と、fn が失敗しうるかの判定 (why_fails) が同じ物を使うので、印と検査は食い違わない。
    //
    // Sink の口:
    //   emit_statement(Assert)        検査の文を出す
    //   float_fits(value, to)         value を to に変換できるかを聞く式。言語が式の中で投げるなら空
    //   member_is_present(e)          分岐の中の field が在るかを聞く式。同上
    //   failing_call(call, skip)      失敗しうる fn の呼び出しを、式の前で済ませる。skip が真なら呼ばない
    template <class Sink>
    struct ReadChecks {
        Arena& a;
        SideTables& tables;
        Sink& sink;
        bool native_float_cast;
        bool in_fn;
        std::set<std::uint32_t>& hoisted;                 // この文でもう呼んだ呼び出し
        std::set<std::uint32_t>* visiting = nullptr;      // why_fails が見た fn
        const std::set<std::uint32_t>* safe = nullptr;    // in_fn: 守られた読み (safe_reads)。無ければ添字と分岐の field は見ない
        std::set<std::uint32_t> open = {};

        Builder builder(NodeAny n) {
            return Builder{a, a.header_at(n.id())->loc};
        }

        bool unguarded(NodeAny n) {
            return !in_fn || (safe && !safe->contains(n.id()));
        }

        bool callee_fails(Node<Call> c);

        // if / elif の条件。2 つ目からは、手前が全部偽の時だけ評価する。
        expected<void> check_conditions(Node<ConditionalExpr> chain) {
            Node<Expr> skip;
            auto b = builder(chain);
            for (auto& blk : chain.ref(a)->blocks) {
                auto cs = blk.template as_any<ConditionalStatement>();
                if (!cs || is_default_cond(a, cs.ref(a)->condition)) {
                    break;
                }
                auto r = check_reads(cs.ref(a)->condition, skip);
                if (!r) {
                    return r;
                }
                skip = b.join(BinaryOp::logical_or, skip, cs.ref(a)->condition, b.bool_type());
            }
            return {};
        }

        bool lacks_member(Node<UnionType> u) {
            if (!u) {
                return false;
            }
            bool has_default = false;
            for (auto& cand : u.ref(a)->candidates) {
                auto f = cand.ref(a)->field;
                if (!f || lacks_member(strip_wrappers(a, f.ref(a)->type).template as_any<UnionType>())) {
                    return true;
                }
                has_default = has_default || is_default_cond(a, cand.ref(a)->cond);
            }
            return !has_default;
        }

        // e が、分岐の中の field を外から読む式で、それを持たない腕があるか。
        bool may_be_absent(Node<Expr> e) {
            if (!e.as_any<Reference>() && !e.as_any<MemberAccess>()) {
                return false;
            }
            return e.ref(a)->type && lacks_member(strip_wrappers(a, e.ref(a)->type).template as_any<UnionType>());
        }

        // e が浮動小数の値から整数 (か、下地のある enum) への変換なら、その値と行き先。
        struct FloatToInt {
            Node<Expr> value;
            Node<IntType> to;
        };
        std::optional<FloatToInt> float_to_int(Node<Expr> e) {
            Node<Arguments> args;
            if (auto c = e.as_any<Cast>()) {
                args = c.ref(a)->arguments;
            }
            else if (auto c = e.as_any<Call>()) {
                args = c.ref(a)->arguments;  // Enum(x)
            }
            if (!args || args.ref(a)->arguments.size() != 1 || !e.ref(a)->type) {
                return std::nullopt;
            }
            auto to = strip_wrappers(a, e.ref(a)->type);
            if (auto en = to.template as_any<EnumType>()) {
                auto base = en.ref(a)->base;
                to = base && base.ref(a)->base_type ? strip_wrappers(a, base.ref(a)->base_type) : Node<Type>{};
            }
            else if (e.as_any<Call>()) {
                return std::nullopt;
            }
            auto it = to ? to.template as_any<IntType>() : Node<IntType>{};
            auto value = args.ref(a)->arguments[0].ref(a)->value;
            if (!it || float_bits(a, value.ref(a)->type) == 0) {
                return std::nullopt;
            }
            return FloatToInt{value, it};
        }

        // skip の中に、b が 0 なら真になる項 (`b == 0`、`!(b != 0)`) があるか。書いた人が
        // `b != 0 && a / b` と先に調べている。
        bool skips_zero(Node<Expr> skip, Node<Expr> b) {
            auto e = strip_paren(a, skip);
            auto want = BinaryOp::equal;
            if (auto u = e.as_any<Unary>(); u && u.ref(a)->op == UnaryOp::not_) {
                e = strip_paren(a, u.ref(a)->target);
                want = BinaryOp::not_equal;
            }
            auto bin = e.as_any<Binary>();
            if (!bin) {
                return false;
            }
            auto l = bin.ref(a)->left;
            auto r = bin.ref(a)->right;
            // x || y と !(x && y) は、片方が決めれば全体が真
            if (want == BinaryOp::equal && bin.ref(a)->op == BinaryOp::logical_or) {
                return skips_zero(l, b) || skips_zero(r, b);
            }
            if (want == BinaryOp::not_equal && bin.ref(a)->op == BinaryOp::logical_and) {
                auto not_ = [&](Node<Expr> x) { return builder(x).not_(x, builder(x).bool_type()); };
                return skips_zero(not_(l), b) || skips_zero(not_(r), b);
            }
            if (bin.ref(a)->op != want) {
                return false;
            }
            auto is_zero = [&](Node<Expr> x) {
                auto n = const_int(a, tables, strip_paren(a, x));
                return n && n->magnitude == 0;
            };
            auto same = [&](Node<Expr> x) { return unparse_node(a, strip_paren(a, x)) == unparse_node(a, strip_paren(a, b)); };
            return (is_zero(r) && same(l)) || (is_zero(l) && same(r));
        }

        // 整数の割り算 (ADR 0056): 除数が 0 でないことと、商が型に入ることを、割る前に確かめる。
        // 最小値 / -1 だけが入らない。最小値 % -1 は 0。
        expected<void> check_division(BinaryOp op, Node<Expr> left, Node<Expr> right, Node<Type> type, Node<Expr> skip) {
            if (float_bits(a, left.ref(a)->type) || float_bits(a, right.ref(a)->type)) {
                return {};
            }
            auto b = builder(right);
            auto n = const_int(a, tables, strip_paren(a, right));
            if (n && n->magnitude == 0) {
                return unexpect_loc_error(right, "division by zero");
            }
            auto either = [&](Node<Expr> r) { return b.join(BinaryOp::logical_or, skip, r, b.bool_type()); };
            if (!n && !strip_paren(a, right).template as_any<Sizeof>() && !(skip && skips_zero(skip, right))) {
                auto r = sink.emit_statement(b.assert_(either(b.bin(BinaryOp::not_equal, right, b.lit(0), b.bool_type()))));
                if (!r) {
                    return r;
                }
            }
            auto it = type ? strip_wrappers(a, type).template as_any<IntType>() : Node<IntType>{};
            if (op != BinaryOp::div || !it || !it.ref(a)->is_signed || (n && !(n->negative && n->magnitude == 1))) {
                return {};
            }
            auto signed_bits = [&](Node<Expr> e) -> std::size_t {
                auto t = e.ref(a)->type ? strip_wrappers(a, e.ref(a)->type).template as_any<IntType>() : Node<IntType>{};
                return !t ? 64 : t.ref(a)->is_signed ? std::size_t(t.ref(a)->bit_size) : 0;
            };
            const std::size_t bits = it.ref(a)->bit_size;
            auto minimum = std::uint64_t(1) << (bits - 1);
            auto l = const_int(a, tables, strip_paren(a, left));
            if (l ? !(l->negative && l->magnitude == minimum) : signed_bits(left) < bits || (!n && signed_bits(right) == 0)) {
                return {};  // 左が最小値になれないか、右が -1 になれない
            }
            auto negative = [&](std::uint64_t v) {
                auto lit = a.make<IntLiteral>(b.loc);
                lit->value = std::to_string(v);
                lit->type = it;
                auto u = a.make<Unary>(b.loc);
                u->op = UnaryOp::minus_sign;
                u->target = lit;
                u->type = it;
                Node<Expr> e = u;
                tables.template table<ConstantValue>().set(e, ConstantValue{.kind = EvalKind::integer, .integer = v, .is_negative = true});
                return e;
            };
            Node<Expr> bad = l ? Node<Expr>{} : b.bin(BinaryOp::equal, left, negative(minimum), b.bool_type());
            if (!n) {
                bad = b.join(BinaryOp::logical_and, bad, b.bin(BinaryOp::equal, right, negative(1), b.bool_type()), b.bool_type());
            }
            if (!bad) {
                return unexpect_loc_error(right, "the quotient does not fit in i{}", bits);
            }
            return sink.emit_statement(b.assert_(either(b.not_(bad, b.bool_type()))));
        }

        // 式を評価する前に、添字が配列の中にあることと、分岐の中の field を外から読むなら
        // それが在ること、整数にする浮動小数の値がその型に入ること、割り算ができることを確かめる。範囲の外を読んだ時の
        // 動きは言語ごとに違う (Go は panic、TS は undefined)。&& / || / 三項の片側は、
        // skip が真ならその側は評価しないので確かめない。式にどちらも無ければ何も出さない。
        // fn の中 (in_fn) では、守られていて失敗しない読みを除く (safe_reads.hpp)。
        expected<void> check_reads(NodeAny n, Node<Expr> skip = nullref) {
            if (!n || n.as_any<Type>() || n.as_any<Available>()) {
                return {};  // available(x) は x を読まない
            }
            if (auto* low = n.as_any<Expr>() ? tables.table<LoweredImplicitInt>().get(n.as_any<Expr>()) : nullptr; low && open.insert(n.id()).second) {
                // 整数として読む format の値。値そのものでなく、変換する fn の呼び出しになる。
                auto r = check_reads(low->expr, skip);
                open.erase(n.id());
                return r;
            }
            auto b = builder(n);
            auto either = [&](Node<Expr> l, Node<Expr> r) { return b.join(BinaryOp::logical_or, l, r, b.bool_type()); };
            auto negate = [&](Node<Expr> e) { return b.not_(e, b.bool_type()); };
            if (auto bin = n.as_any<Binary>(); bin && (bin.ref(a)->op == BinaryOp::logical_and || bin.ref(a)->op == BinaryOp::logical_or)) {
                auto l = bin.ref(a)->left;
                auto r = check_reads(l, skip);
                if (!r) {
                    return r;
                }
                return check_reads(bin.ref(a)->right, either(skip, bin.ref(a)->op == BinaryOp::logical_and ? negate(l) : l));
            }
            if (auto c = n.as_any<Cond>()) {
                auto cond = c.ref(a)->cond;
                auto r = check_reads(cond, skip);
                if (r) {
                    r = check_reads(c.ref(a)->then, either(skip, negate(cond)));
                }
                if (r) {
                    r = check_reads(c.ref(a)->els, either(skip, cond));
                }
                return r;
            }
            expected<void> r;
            traverse(a, n, [&](NodeAny child) {
                if (r) {
                    r = check_reads(child, skip);
                }
            });
            if (auto e = n.as_any<Expr>(); r && e && unguarded(e) && may_be_absent(e)) {
                if constexpr (requires { sink.unguarded_member(e); }) {
                    sink.unguarded_member(e);
                }
                if (auto ok = sink.member_is_present(e)) {
                    return sink.emit_statement(b.assert_(either(skip, ok)));
                }
            }
            if (auto bin = n.as_any<Binary>(); r && bin && (bin.ref(a)->op == BinaryOp::div || bin.ref(a)->op == BinaryOp::mod)) {
                return check_division(bin.ref(a)->op, bin.ref(a)->left, bin.ref(a)->right, bin.ref(a)->type, skip);
            }
            if (auto as = n.as_any<Assign>(); r && as && (as.ref(a)->op == BinaryOp::div_assign || as.ref(a)->op == BinaryOp::mod_assign)) {
                auto op = as.ref(a)->op == BinaryOp::div_assign ? BinaryOp::div : BinaryOp::mod;
                return check_division(op, as.ref(a)->assignee, as.ref(a)->value, as.ref(a)->assignee.ref(a)->type, skip);
            }
            if (auto e = n.as_any<Expr>(); r && e) {
                Node<Expr> ok;
                if (auto conv = float_to_int(e)) {
                    ok = sink.float_fits(conv->value, conv->to);
                }
                else if (auto c = e.as_any<Cast>(); c && !native_float_cast && c.ref(a)->arguments.ref(a)->arguments.size() == 1) {
                    auto value = c.ref(a)->arguments.ref(a)->arguments[0].ref(a)->value;
                    if (narrows_float(a, tables, value, c.ref(a)->type)) {
                        ok = sink.float_fits(value, c.ref(a)->type);
                    }
                }
                if (ok) {
                    return sink.emit_statement(b.assert_(either(skip, ok)));
                }
            }
            if (auto c = n.as_any<Call>(); r && c && !hoisted.contains(c.id()) && callee_fails(c)) {
                // 木は同じ呼び出しを 2 か所から持つことがある (match の値)。先に評価する方で 1 度だけ呼ぶ。
                hoisted.insert(c.id());
                return sink.failing_call(c, skip);
            }
            auto ix = n.as_any<Index>();
            if (!r || !ix || !unguarded(ix)) {
                return r;
            }
            auto base = ix.ref(a)->base;
            auto index = ix.ref(a)->index;
            auto arr = base && base.ref(a)->type ? strip_wrappers(a, base.ref(a)->type).template as_any<ArrayType>() : Node<ArrayType>{};
            if (!arr || (index.ref(a)->type && has_format_element(a, strip_wrappers(a, index.ref(a)->type)))) {
                return r;  // format の値の添字は、式を綴る所が理由を付けて断る
            }
            auto len = arr.ref(a)->length;
            auto fixed = len && !len.template as_any<Range>() ? const_uint(a, tables, len) : std::nullopt;
            auto at = const_uint(a, tables, index);
            if (fixed && at && *at < *fixed) {
                return r;
            }
            if constexpr (requires { sink.unguarded_index(ix); }) {
                sink.unguarded_index(ix);
            }
            auto member = a.make<Ident>(b.loc);
            member->identifier = "length";
            auto length = a.make<MemberAccess>(b.loc);
            length->base = base;
            length->member = member;
            length->type = b.int_type(64);
            Node<Expr> ok = b.bin(BinaryOp::less, index, length, b.bool_type());
            auto it = index.ref(a)->type ? strip_wrappers(a, index.ref(a)->type).template as_any<IntType>() : Node<IntType>{};
            if (it && it.ref(a)->is_signed) {
                ok = b.bin(BinaryOp::logical_and, b.bin(BinaryOp::grater_or_eq, index, b.lit(0), b.bool_type()), ok, b.bool_type());
            }
            return sink.emit_statement(b.assert_(either(skip, ok)));
        }
    };

    // fn が失敗しうるなら、最初に見つけた理由 (利用者に見せる文)。書いた人は何も書かないので、本体から決める:
    // error()、bool を返さない fn の検査、割り算、浮動小数からの変換、失敗しうる fn の呼び出し。
    // bool を返す fn の検査は false を返すだけで、失敗ではない (ADR 0033)。
    struct WhyFails {
        Arena& a;
        SideTables& tables;
        bool native_float_cast;
        std::set<std::uint32_t> visiting = {};
        std::set<std::uint32_t> hoisted = {};
        std::optional<std::string> why = std::nullopt;
        std::string hint = {};  // .bgn をどう書けば、失敗しない fn のままになるか
        std::set<std::uint32_t> safe = {};
        bool in_body = false;

        void found(NodeAny at, std::string_view what) {
            if (!why) {
                auto loc = a.header_at(at.id())->loc;
                why = std::format("{} at {}:{}", what, loc.line, loc.col);
            }
        }
        expected<void> emit_statement(Node<Statement> s) {
            found(s, "a division");
            return {};
        }
        Node<Expr> float_fits(Node<Expr> value, Node<Type>) {
            found(value, "a conversion");
            return nullref;
        }
        Node<Expr> member_is_present(Node<Expr>) {
            return nullref;
        }
        void unguarded_index(Node<Index> ix) {
            auto base = unparse_node(a, ix.ref(a)->base);
            auto index = unparse_node(a, strip_paren(a, ix.ref(a)->index));
            if (!why) {
                hint = std::format("a condition such as `{} < {}.length` around it, or `for i in {}.length` with {}[i], shows that it cannot", index, base, base, base);
            }
            found(ix, std::format("{}[{}], which may be out of range,", base, index));
        }
        void unguarded_member(Node<Expr> e) {
            auto text = unparse_node(a, e);
            if (!why) {
                hint = std::format("a condition `available({})` around it shows that it cannot", text);
            }
            found(e, std::format("{}, which may be absent,", text));
        }
        expected<void> failing_call(Node<Call> c, Node<Expr>);

        const std::set<std::uint32_t>* guarded() const {
            return in_body ? &safe : nullptr;
        }

        void expression(NodeAny n) {
            hoisted.clear();
            // 出せない式の理由は、その式を出す所で言う。
            (void)ReadChecks<WhyFails>{a, tables, *this, native_float_cast, true, hoisted, &visiting, guarded()}.check_reads(n);
        }

        std::optional<std::string> of(Node<Function> fn) {
            if (!fn || !visiting.insert(fn.id()).second) {
                return std::nullopt;
            }
            safe = safe_reads(a, tables, fn);
            in_body = true;
            auto rt = fn.ref(a)->return_type;
            body(fn.ref(a)->body, rt && strip_wrappers(a, rt).as_any<BoolType>());
            return why;
        }

        void body(Node<Body> b, bool returns_bool) {
            if (!b) {
                return;
            }
            for (auto& s : std::vector(b.ref(a)->statements)) {
                if (why) {
                    return;
                }
                statement(s, returns_bool);
            }
        }

        void statement(Node<Statement> s, bool returns_bool) {
            if (auto ee = s.as_any<ExplicitError>()) {
                found(s, unparse_node(a, s));
            }
            else if (auto as = s.as_any<Assert>()) {
                expression(as.ref(a)->expr);
                if (!returns_bool) {
                    found(s, "a check");
                }
            }
            else if (auto c = s.as_any<ConditionalExpr>()) {
                if (auto m = c.as_any<Match>()) {
                    lowering::Context lc{a, tables};
                    c = lowering::lower_match(lc, m);
                }
                if (!c) {
                    return;
                }
                hoisted.clear();
                (void)ReadChecks<WhyFails>{a, tables, *this, native_float_cast, true, hoisted, &visiting, guarded()}.check_conditions(c);
                for (auto& blk : std::vector(c.ref(a)->blocks)) {
                    body(blk.ref(a)->body, returns_bool);
                }
            }
            else if (auto loop = s.as_any<Loop>()) {
                for (NodeAny part : {NodeAny(loop.ref(a)->init), NodeAny(loop.ref(a)->condition), NodeAny(loop.ref(a)->step)}) {
                    expression(part);
                }
                body(loop.ref(a)->body, returns_bool);
            }
            else if (auto rl = s.as_any<RangeLoop>()) {
                expression(rl.ref(a)->binding.ref(a)->value);
                body(rl.ref(a)->body, returns_bool);
            }
            else if (!s.as_any<Function>() && !s.as_any<Format>()) {
                expression(s);
            }
        }
    };

    inline Node<Function> called_fn(Arena& a, SideTables& tables, Node<Call> c) {
        if (auto fn = callee_fn(a, tables, c)) {
            return fn;
        }
        auto m = callee_method(a, tables, c);
        return m ? m->fn : Node<Function>{};
    }

    inline std::optional<std::string> why_fails(Arena& a, SideTables& tables, Node<Function> fn, bool native_float_cast) {
        return WhyFails{a, tables, native_float_cast}.of(fn);
    }

    // fn が失敗しうるなら、生成の時に伝える文。
    inline std::string failing_fn_note(Arena& a, SideTables& tables, Node<Function> fn, bool native_float_cast) {
        WhyFails w{a, tables, native_float_cast};
        auto why = w.of(fn);
        return why ? std::format("fn {} can fail: {}{}", name_of(a, fn), *why, w.hint.empty() ? "" : "; " + w.hint) : "";
    }

    inline expected<void> WhyFails::failing_call(Node<Call> c, Node<Expr>) {
        found(c, std::format("a call of {}", name_of(a, called_fn(a, tables, c))));
        return {};
    }

    template <class Sink>
    bool ReadChecks<Sink>::callee_fails(Node<Call> c) {
        auto fn = called_fn(a, tables, c);
        if (!fn) {
            return false;
        }
        if (visiting) {
            WhyFails inner{a, tables, native_float_cast, *visiting};
            auto bad = inner.of(fn).has_value();
            *visiting = std::move(inner.visiting);
            return bad;
        }
        return why_fails(a, tables, fn, native_float_cast).has_value();
    }

    template <class Derived>
    struct Walker {
        Arena& a;
        SideTables& tables;
        lowering::Context lc;
        bool decode = true;
        // encode を書かずに数える。decode が false のときだけ意味を持つ。
        bool counting = false;
        lowering::BitLayout layout;
        std::set<std::size_t> routed_started;
        // 今歩いている文の場所 (配列の後ろに何が来るかを引くため)。
        Node<Body> cur_body;
        std::size_t cur_index = 0;
        // decode: 手前の配列が終端として読み終えた field。その field 自身では読まない。
        std::set<std::uint32_t> consumed;
        // 部分範囲の中で読んでいる field。
        Node<Field> subrange_field;
        // 今の長さの無い配列の要素が進むか。maybe なら、言語の口が 1 要素ごとに確かめる。
        lowering::Progress element_progress = lowering::Progress::some;
        // 今どこを読み書きしているか (エラーメッセージ用)。
        Node<Format> current_format;
        Node<Field> current_field;
        std::string_view current_fn;
        // 今いる分岐 (lower_match する前の元のノード) と腕の body。branch_arm を
        // 呼ぶ前に入れる。腕の body は lower_match が複製せず元を指すので、元の
        // 腕 (match の値や if の条件) を body で引ける。判別子つきの union を
        // 出す言語が「どの腕か」を知るためのもので、使わない言語は読まなくてよい。
        Node<ConditionalExpr> cur_branch;
        Node<Body> cur_arm;

        // 分岐の腕に入った所と、どの腕にも入らない所 (else の無い分岐の最後)。どの腕の
        // 値かを確かめる / 残す言語が上書きする。
        expected<void> arm_begin(Node<Body>) {
            return {};
        }
        expected<void> no_arm(Node<ConditionalExpr>) {
            return {};
        }
        void arm_leave(Node<Body>) {}

        // `Format::field` (custom fn の中なら `Format::decode`)。.bgn の名前のまま。
        // どの言語のエラーメッセージにも同じ場所が出るよう、ここで決める。
        std::string where() {
            std::string out(current_format ? name_of(a, current_format) : "");
            if (current_field && !name_of(a, current_field).empty()) {
                return out + "::" + std::string(name_of(a, current_field));
            }
            if (current_field) {
                return out + "::(unnamed field)";
            }
            if (!current_fn.empty()) {
                return out + "::" + std::string(current_fn);
            }
            return out;
        }

        // 値が field の幅に入るかの検査を出さない (backend/range_check.hpp)
        bool no_range_check = false;
        bool no_peek_check = false;
        // 終わりの印までの配列の中に印が在るかの検査を出さない (ADR 0093)
        bool no_terminator_check = false;
        // 文字列の field (`magic :"PNG"`) の値が .bgn と同じかの検査を出さない (同上)
        bool no_literal_check = false;
        // f32(x) / f16(x) で有限の値が範囲を超えるかの検査を出さない (同上)
        bool native_float_cast = false;
        std::set<std::uint32_t> hoisted;  // この文でもう呼んだ、失敗しうる fn の呼び出し

        Walker(Arena& a, SideTables& t)
            : a(a), tables(t), lc{a, t} {}

        Derived& d() {
            return static_cast<Derived&>(*this);
        }

        Builder builder(NodeAny origin) {
            return Builder{a, origin.ref(a).loc()};
        }

        // fmt を 1 方向ぶん歩く。
        expected<void> run(Node<Format> fmt, bool dec) {
            decode = dec;
            current_format = fmt;
            current_field = nullref;
            current_fn = {};
            layout = lowering::bit_layout(lc, fmt);
            routed_started.clear();
            consumed.clear();
            run_tails.clear();
            made_data.clear();
            made_length.clear();
            return body(fmt.ref(a)->body);
        }

        expected<void> body(Node<Body> b) {
            if (!b) {
                return {};
            }
            auto saved_body = cur_body;
            auto saved_index = cur_index;
            auto& stmts = b.ref(a)->statements;
            std::vector<lowering::FromBytes> plans;
            if (current_fn.empty() && current_format) {
                auto found = lowering::from_bytes(lc, current_format, b);
                if (!found) {
                    return unexpect_loc_error(found.error().where, "{}", found.error().message);
                }
                plans = std::move(*found);
            }
            if (!decode) {
                auto found = lowering::peek_checks(lc, b);
                if (!found) {
                    return unexpect_loc_error(found.error().where, "{}", found.error().message);
                }
                for (auto& check : *found) {
                    peek_checks[check.next.id()].push_back(check.holds);
                }
            }
            for (std::size_t i = 0; i < stmts.size(); i++) {
                cur_body = b;
                cur_index = i;
                for (auto& p : plans) {
                    if (!decode && p.at == i) {
                        if (auto r = make_bytes(p); !r) {
                            return r;
                        }
                    }
                }
                auto r = statement(stmts[i]);
                if (!r) {
                    return r;
                }
            }
            cur_body = saved_body;
            cur_index = saved_index;
            return {};
        }

        ReadChecks<Derived> checks() {
            return {a, tables, d(), native_float_cast, !current_fn.empty(), hoisted};
        }
        expected<void> check_reads(NodeAny n) {
            return checks().check_reads(n);
        }

        // field の型の長さ、部分範囲の長さ、期待値の中の、添字と分岐の中の field。
        expected<void> check_field_reads(Node<Field> f) {
            if (!current_fn.empty()) {
                return {};
            }
            auto r = check_reads(lowering::subrange_length(lc, f));
            r = r ? check_reads(lowering::subrange_offset(lc, f)) : r;
            auto type = strip_wrappers(a, f.ref(a)->type);
            while (auto arr = r ? type.template as_any<ArrayType>() : Node<ArrayType>{}) {
                r = check_reads(arr.ref(a)->length);
                type = strip_wrappers(a, arr.ref(a)->element_type);
            }
            return r ? check_reads(field_args(a, f).expected) : r;
        }

        // 文を codec_role (nodes.json が正本、nodegen が全ノードに付いていることを
        // 確かめる) で振り分ける。ノードの種類を足しても役割さえ書けばここは
        // 変わらない。役割を足したら switch が網羅していないと警告が出る。
        expected<void> statement(Node<Statement> s) {
            hoisted.clear();
            switch (codec_role(s.type())) {
                case CodecRole::field:
                    return field(s.as_any<Field>());
                case CodecRole::branch:
                    return branch(s.as_any<ConditionalExpr>());
                case CodecRole::define:
                case CodecRole::assign:
                case CodecRole::check:
                case CodecRole::error:
                    if (current_fn.empty()) {
                        auto r = check_reads(s);
                        if (!r) {
                            return r;
                        }
                    }
                    return d().emit_statement(s);
                case CodecRole::flow:
                    return d().flow(s);  // format の途中で読み書きを終える
                case CodecRole::directive:
                    // 順は field ごとに FieldEndian に載っている。実行時に決まる順は
                    // scalar_shape が dynamic_order として渡す。その値を入れる変数
                    // (lowering::lower_endian_variable の endian<id>) を置くのは言語の口。
                    return d().directive(s);
                case CodecRole::declaration:
                    return {};
                case CodecRole::expression:
                    // 検査は parser が Assert にしている。残りは値を捨てる文で、bind/unused_check が
                    // warning を出した物。呼び出しがあれば、副作用のために式は出す。
                    if (!has_call(a, s.as_any<Expr>())) {
                        return {};
                    }
                    if (auto r = check_reads(s); !r) {
                        return r;
                    }
                    return d().emit_statement(s);
                case CodecRole::loop:
                    return calculating_loop(s);
                case CodecRole::not_statement:
                    break;
            }
            return unexpect_loc_error(s, "{} cannot stand as a statement", kind_text(s.type()));
        }

        // --- field の振り分け ------------------------------------------------

        // 式が input.offset を使うか。
        bool reads_offset(NodeAny n) {
            bool found = false;
            if (n) {
                visit_all(a, n, [&](NodeAny x) {
                    auto m = x.as_any<MemberAccess>();
                    auto base = m ? strip_paren(a, m.ref(a)->base).template as_any<SpecialLiteral>() : Node<SpecialLiteral>{};
                    found = found || (base && base.ref(a)->kind == SpecialLiteralKind::input_ && ident_text(a, m.ref(a)->member) == "offset");
                    return !found;
                });
            }
            return found;
        }

        expected<void> field(Node<Field> f) {
            if (!is_layout_field(a, f)) {
                return {};
            }
            if (auto args = field_args(a, f); reads_offset(args.expected)) {
                // 読む側は field の後、書く側は前で比べるので、同じ位置にならない
                return unexpect_loc_error(f, "input.offset in the value of a field; compare the field with it in a statement of its own");
            }
            if (auto bytes = lowering::bytes_input(lc, f)) {
                // 読む先が他の field のバイト列 (lowering/from_bytes)
                if (!current_fn.empty()) {
                    return unexpect_loc_error(bytes, "input = <bytes> (a field read from the bytes of another field) is not supported in a fn");
                }
                if (!decode) {
                    return {};  // data を書く前に make_bytes が書いている
                }
                return from_other_bytes(f, [&] { return d().bytes_range(f, bytes, [&] { return field_here(f); }); });
            }
            auto peek = lowering::is_peek(lc, f);
            if (!peek) {
                return unexpect_loc_error(peek.error().where, "{}", peek.error().message);
            }
            if (*peek) {
                return peeked_field(f);
            }
            if (auto r = check_peeked(f); !r) {
                return r;
            }
            if (counting && made_data.contains(f.id())) {
                return d().count_made(f);
            }
            return field_here(f);
        }

        // `next :u8(input.peek = true)` の次に書く field の前の検査 (lowering/peek)。
        std::map<std::uint32_t, std::vector<Node<Expr>>> peek_checks;

        expected<void> check_peeked(Node<Field> f) {
            auto it = peek_checks.find(f.id());
            if (decode || no_peek_check || it == peek_checks.end()) {
                return {};
            }
            for (auto& holds : it->second) {
                hoisted.clear();
                auto check = builder(holds).assert_(holds);
                auto r = check_reads(check);
                if (r) {
                    r = d().emit_statement(check);
                }
                if (!r) {
                    return r;
                }
            }
            return {};
        }

        // 終わりの印までの配列を encode が書いた後に、印が早く現れないかを見るなら、その印。
        // 数える時は byte が無いので見ない (大きさは変わらない)。
        std::optional<std::string> checked_terminator(const lowering::FieldFollow& follow) {
            if (decode || counting || no_terminator_check || follow.kind != lowering::FieldFollow::Kind::constant || !follow.next) {
                return std::nullopt;
            }
            auto mark = lowering::literal_bytes(lc, follow.next.ref(a)->type);
            return mark && !mark->empty() ? mark : std::nullopt;
        }

        // data が印の先頭の n byte で終わると、後ろに書く印と合わせて早く印が現れる n
        // (印 "abab" なら 2)。
        static std::vector<std::size_t> mark_overlaps(std::string_view mark) {
            std::vector<std::size_t> out;
            for (std::size_t n = 1; n < mark.size(); n++) {
                if (mark.substr(n) == mark.substr(0, mark.size() - n)) {
                    out.push_back(n);
                }
            }
            return out;
        }

        static constexpr std::string_view terminator_error = "the array has the string that ends it";

        // 読むが位置を進めない field。encode は引数の値だけを見て、何も書かない。
        expected<void> peeked_field(Node<Field> f) {
            if (!current_fn.empty()) {
                return unexpect_loc_error(f, "a field with input.peek is not supported in a fn");
            }
            auto args = field_args(a, f);
            if (!decode) {
                if (!args.expected) {
                    return {};
                }
                auto b = builder(f);
                auto check = b.assert_(b.bin(BinaryOp::equal, lowering::field_ref(lc, f), args.expected, b.bool_type()));
                auto r = check_reads(check);
                return r ? d().emit_statement(check) : r;
            }
            auto shape = lowering::scalar_shape(lc, f, f.ref(a)->type);
            if (!shape || shape->kind == lowering::ScalarShape::Kind::float_) {
                return unexpect_loc_error(f, "input.peek of this field is not supported here: its type is not an integer of whole bytes");
            }
            if (args.named != 1) {
                return unexpect_loc_error(f, "input.peek of this field is not supported here: it has another argument that changes how it is read");
            }
            if (auto* pl = layout.find(f); pl && pl->kind != lowering::BitPlace::Kind::flat) {
                return unexpect_loc_error(f, "input.peek of this field is not supported here: it does not start at a byte");
            }
            auto r = check_field_reads(f);
            return r ? d().peeked(f, shape->bytes, [&] { return d().scalar(f, *shape, target_of(f)); }) : r;
        }

        // encode: x を別の byte 列に書き、data とその長さに入れる。数える時は大きさだけを覚える。
        expected<void> make_bytes(const lowering::FromBytes& plan) {
            auto saved_field = current_field;
            current_field = plan.field;
            auto r = check_reads(plan.length_expr);
            if (r) {
                r = from_other_bytes(plan.field, [&] { return d().make_bytes(plan, [&] { return field_here(plan.field); }); });
            }
            if (r && counting) {
                made_data.insert(plan.data.id());
                if (plan.length) {
                    made_length.insert(plan.length.id());
                }
            }
            current_field = saved_field;
            return r;
        }
        std::set<std::uint32_t> made_data, made_length;

        // f は自分だけの入力 (出力) を持つ。終わりはその入力の終わりで、`input = ..` は済んだ引数。
        expected<void> from_other_bytes(Node<Field> f, auto&& inner) {
            auto saved = subrange_field;
            auto saved_field = current_field;
            subrange_field = current_field = f;
            auto r = inner();
            subrange_field = saved;
            current_field = saved_field;
            return r;
        }

        // 今の入力 (出力) の、今の位置にある field。
        expected<void> field_here(Node<Field> f) {
            auto saved_field = current_field;
            current_field = f;
            hoisted.clear();
            auto r = expected<void>{};
            for (auto s : lowering::state_assignments(lc, f)) {
                r = check_reads(s);
                if (r) {
                    r = d().emit_statement(s);
                }
                if (!r) {
                    break;
                }
            }
            if (r) {
                r = check_width(f);
            }
            if (r) {
                r = field_inner(f);
            }
            current_field = saved_field;
            return r;
        }

        // encode の前に、整数の値が field の幅に入るかを見る。書く側は mask と shift で
        // 切るので、ここで止めないと入らない値が黙って別の値になる。
        // 配列は要素ごと (depth は配列の深さ)。名前の無い field は値を持たない。
        expected<void> check_width(Node<Field> f) {
            if (decode || no_range_check || name_of(a, f).empty() || (counting && made_length.contains(f.id()))) {
                return {};
            }
            if (layout.find(f)) {
                // 群の中の format の field。その format の encode を通らないので、ここで見る。
                auto members = lowering::nested_bit_members(lc, f);
                if (!members.empty() && members.front().path.size() > 1) {
                    auto r = prepare_bits(f, lowering::field_ref(lc, f));  // 配列の長さを、要素を見る前に
                    if (!r) {
                        return r;
                    }
                }
                for (auto& m : members) {
                    if (name_of(a, m.field).empty() || m.path.size() == 1) {
                        continue;  // 配列の配列は下で見る
                    }
                    auto r = d().width_check(m.field, member_ref(m), 0, m.bits, m.is_signed);
                    if (!r) {
                        return r;
                    }
                }
            }
            auto type = strip_wrappers(a, f.ref(a)->type);
            std::size_t depth = 0;
            while (auto arr = type.template as_any<ArrayType>()) {
                type = strip_wrappers(a, arr.ref(a)->element_type);
                depth++;
            }
            if (auto e = type.template as_any<EnumType>()) {
                type = strip_wrappers(a, e.ref(a)->base.ref(a)->base_type);
            }
            if (auto fl = type.template as_any<FloatType>()) {
                return d().float_width_check(f, lowering::field_ref(lc, f), depth, fl.ref(a)->bit_size);
            }
            auto it = type.template as_any<IntType>();
            if (!it) {
                return {};
            }
            return d().width_check(f, lowering::field_ref(lc, f), depth, it.ref(a)->bit_size, it.ref(a)->is_signed);
        }

        expected<void> field_inner(Node<Field> f) {
            if (decode && consumed.contains(f.id())) {
                return {};
            }
            auto checked = check_field_reads(f);
            if (!checked) {
                return checked;
            }
            if (auto* pl = layout.find(f)) {
                switch (pl->kind) {
                    case lowering::BitPlace::Kind::refused:
                        return unexpect_loc_error(f, "{}", lowering::bit_refusal_message(pl->why));
                    case lowering::BitPlace::Kind::flat:
                        if (pl->member == 0) {
                            return d().flat_group(layout.flat[pl->group]);
                        }
                        return {};
                    case lowering::BitPlace::Kind::routed: {
                        if (!routed_started.contains(pl->group)) {
                            routed_started.insert(pl->group);
                            auto r = d().routed_begin(pl->group);
                            if (!r) {
                                return r;
                            }
                        }
                        return d().routed(pl->group, pl->member);
                    }
                }
            }
            if (auto len = lowering::subrange_length(lc, f)) {
                if (auto n = lowering::subrange_arg_count(lc, f); n > 2) {
                    return unexpect_loc_error(f, "input.subrange takes 1 or 2 arguments, got {}", n);
                }
                auto at = lowering::subrange_offset(lc, f);
                if (at) {
                    if (auto ok = check_offset_recursion(f); !ok) {
                        return ok;
                    }
                }
                // `input = input.subrange(n)`: その field を長さ n の部分範囲の
                // 中で読み書きする。範囲の作り方は言語の口。
                auto saved = subrange_field;
                subrange_field = f;
                auto r = d().subrange(f, len, at, [&]() { return typed_field(f); });
                subrange_field = saved;
                return r;
            }
            return typed_field(f);
        }

        // offset の付いた field を通って自分に戻る形式は断る (lowering/offset_range)。
        expected<void> check_offset_recursion(Node<Field> f) {
            auto t = strip_wrappers(a, f.ref(a)->type);
            while (auto arr = t.template as_any<ArrayType>()) {
                t = strip_wrappers(a, arr.ref(a)->element_type);
            }
            auto callee = format_of(a, t);
            auto self = current_format;
            if (callee && self && lowering::decode_reaches(lc, callee, self)) {
                return unexpect_loc_error(f, "format {} reads itself again through input.subrange with an offset, which can go on without end", name_of(a, self));
            }
            return {};
        }

        // 名前つきの引数の数。部分範囲の中で読んでいる field の `input = ...` は数えない
        // (subrange の口が受け持っている)。
        std::size_t named_args(Node<Field> f) {
            auto n = field_args(a, f).named;
            if (f == subrange_field && n > 0) {
                n--;
            }
            if (lowering::byte_map(lc, f) && n > 0) {
                n--;  // input = input.map(..) は配列の口が受け持つ
            }
            if (lowering::has_peek_argument(lc, f) && n > 0) {
                n--;  // input.peek = false (true は peeked_field)
            }
            n -= lowering::state_assignments(lc, f).size();  // field の前に文として出している
            return n;
        }

        // 型で振り分ける。
        expected<void> typed_field(Node<Field> f) {
            auto type = strip_wrappers(a, f.ref(a)->type);
            if (is_unnamed_choice(a, f, field_args(a, f))) {
                return unexpect_loc_error(f, "{}", unnamed_choice_message);
            }
            // `input.align = n`: 次の境界までの padding。位置の持ち方は言語の口。
            // バイト境界に無い位置の field は bit_layout が手前で断っている。
            const char* why = nullptr;
            if (auto unit = lowering::align_bytes(lc, f, &why)) {
                return d().align_padding(f, *unit);
            }
            if (why) {
                return unexpect_loc_error(f, "{}", why);
            }
            if (auto s = type.as_any<StructType>(); s && s.ref(a)->base.as_any<Format>()) {
                if (named_args(f) || field_args(a, f).positional) {
                    return unexpect_loc_error(f, "nested format with arguments");
                }
                return d().nested(f, target_of(f));
            }
            if (auto arr = type.as_any<ArrayType>()) {
                return d().array(f, arr);
            }
            if (auto bytes = lowering::literal_bytes(lc, type)) {
                // 文字列の期待値 (`magic :"ustar\0"`)。読んで比べる / そのまま書く。
                return d().literal_field(f, *bytes, target_of(f));
            }
            if (auto shape = lowering::scalar_shape(lc, f, f.ref(a)->type)) {
                if (named_args(f)) {
                    return unexpect_loc_error(f, "named arguments");
                }
                return d().scalar(f, *shape, target_of(f));
            }
            return unexpect_loc_error(f, "field of type {} is not supported yet", kind_text(type.type()));
        }

        // 書き先。名前のある field は field_ref、無い field は Derived が局所変数を作る。
        // encode で名前の無い field は null (期待値か 0 を書く)。
        Node<Expr> target_of(Node<Field> f) {
            if (!name_of(a, f).empty()) {
                return lowering::field_ref(lc, f);
            }
            if (!decode) {
                return nullref;
            }
            return d().temp_target(f);
        }

        // --- 既定のある口: lowering の文の形 ---------------------------------

        // 順の指定 (`input.endian = ...` など) の位置。既定は何もしない。実行時に
        // 決まる順を読む言語は、ここで endian<id> を宣言して値を入れる。
        expected<void> directive(Node<Statement>) {
            return {};
        }

        // 1 つの値。バイトを手元に揃え (decode) / 書く場所を用意し (encode)、
        // lower_field_* の文を綴る。
        expected<void> scalar(Node<Field> f, const lowering::ScalarShape& s, Node<Expr> target) {
            return lowered_field(f, target, nullref, s.bytes);
        }

        // `[n][n]u16`、`[2][2]Choice`: 要素が配列で、まとめて読めない。array_elements で
        // 要素を 1 つずつ読み書きする。
        bool by_element(Node<ArrayType> arr) {
            auto elem = strip_wrappers(a, arr.ref(a)->element_type);
            if (strip_arrays(a, elem).template as_any<FloatType>()) {
                return true;  // 要素ごとの読み書きは scalar の口が綴る
            }
            return elem.template as_any<ArrayType>() && (has_format_element(a, elem) || !lowering::byte_width(lc, arr.ref(a)->element_type));
        }

        // `content :[..]u8`、固定幅の field、`zeros :[..]T(v)` (ADR 0055)。content を読む前に、
        // 末尾に続く v の長さを数え、後ろに残す長さを run_tails に置いて「後ろは固定幅」の形で
        // 読む。zeros を書く前は、前の値が v で終わらないことを確かめる。
        std::map<std::uint32_t, std::string> run_tails;

        expected<void> trailing_repeat(Node<Field> f, lowering::FieldFollow& follow) {
            const char* why = nullptr;
            auto repeat = lowering::trailing_repeat(lc, cur_body, cur_index, &why);
            if (repeat) {
                follow.kind = follow.eventual = lowering::FieldFollow::Kind::end;
                if (decode) {
                    auto tail = d().scan_run(f, *repeat);
                    if (!tail) {
                        return unexpect(std::move(tail.error()));
                    }
                    run_tails[f.id()] = *tail;
                    follow.kind = lowering::FieldFollow::Kind::fixed;
                    follow.tail_bits = repeat->fixed_bytes * 8;
                }
                return {};
            }
            if (!why && !decode) {
                repeat = lowering::trailing_repeat_of_run(lc, cur_body, cur_index, &why);
                if (repeat) {
                    auto differs = lowering::trailing_border(lc, *repeat, &why);
                    if (differs) {
                        return d().emit_statement(builder(f).assert_(differs));
                    }
                }
            }
            if (why) {
                return unexpect_loc_error(f, "{}", why);
            }
            return {};
        }

        // `payload :[..]u8`、`next :u8`、`icv :[state.n]u8`: 後ろの長さの和を payload の前に求める。
        expected<void> count_tail(Node<Field> f, const lowering::FieldFollow& follow) {
            for (auto& t : follow.tail_lengths) {
                auto r = check_reads(t.count);
                if (!r) {
                    return r;
                }
            }
            auto tail = d().sum_tail(f, follow);
            if (!tail) {
                return unexpect(std::move(tail.error()));
            }
            run_tails[f.id()] = *tail;
            return {};
        }

        // 後ろに残す長さ: 走査や計算で求めた物があればその変数、無ければ固定幅。
        std::string tail_text(Node<Field> f, const lowering::FieldFollow& follow) {
            auto it = run_tails.find(f.id());
            return it != run_tails.end() ? it->second : std::to_string(*follow.tail_bits / 8);
        }

        // 配列。末尾まで / 入れ子 format の要素は既定を持たない。固定幅の要素は
        // 要素の数 * 幅のバイトを揃えて lower_field_* の文 (要素のループ) を綴る。
        expected<void> array(Node<Field> f, Node<ArrayType> arr) {
            auto len = arr.ref(a)->length;
            auto elem = strip_wrappers(a, arr.ref(a)->element_type);
            if (!len || len.as_any<Range>()) {
                // 長さの無い配列。どこまで読むかは後ろに何が来るかで決まる。
                auto follow = lowering::field_follow(lc, cur_body, cur_index);
                if (f == subrange_field) {
                    follow = lowering::FieldFollow{};  // 部分範囲の終わりまで
                }
                else {
                    auto r = trailing_repeat(f, follow);
                    if (r && decode && !follow.tail_lengths.empty()) {
                        r = count_tail(f, follow);
                    }
                    if (!r) {
                        return r;
                    }
                }
                if (lowering::byte_map(lc, f) && follow.kind == lowering::FieldFollow::Kind::constant) {
                    // 終わりは wire の byte で決まり、encode が確かめる値は変換の前の物なので、合わない
                    return unexpect_loc_error(f, "input.map of a field without a length ([..]u8) that ends at the value of a later field is not supported by nast yet");
                }
                element_progress = decode ? lowering::element_progress(lc, arr.ref(a)->element_type) : lowering::Progress::some;
                if (element_progress == lowering::Progress::none) {
                    return unexpect_loc_error(f, "an element of this array takes no bytes, so an array without a length never ends");
                }
                auto r = d().array_until_end(f, arr, target_of(f), follow);
                element_progress = lowering::Progress::some;
                return r;
            }
            const auto args = field_args(a, f);
            if (auto s = elem.as_any<StructType>(); s && s.ref(a)->base.as_any<Format>()) {
                if (named_args(f) || args.positional) {
                    return unexpect_loc_error(f, "array of formats with arguments");
                }
                return d().nested_array(f, arr, target_of(f));
            }
            auto width = lowering::byte_width(lc, arr.ref(a)->element_type);
            if (by_element(arr)) {
                if (named_args(f) || args.positional) {
                    return unexpect_loc_error(f, "array of arrays or of floating point numbers with arguments");
                }
                auto target = target_of(f);
                if (!target) {
                    return unexpect_loc_error(f, "unnamed array of arrays or of floating point numbers");
                }
                return d().array_elements(f, arr, target, 0);
            }
            if (!width) {
                return unexpect_loc_error(f, "array element has no fixed byte width");
            }
            if (named_args(f)) {
                return unexpect_loc_error(f, "array field with named arguments");
            }
            auto target = target_of(f);
            auto b = builder(f);
            Node<Expr> count = len;
            if (auto n = const_uint(a, tables, len)) {
                return lowered_field(f, target, nullref, *n * *width);
            }
            // 実行時に決まる数。decode はバイトを先に揃えてから書き先を確保する
            // (入力から来た数で先に確保すると、入力が持っていない量を確保しうる)。
            // encode は数を確かめる。
            auto nbytes = b.bin(BinaryOp::mul, b.paren(count), b.lit(*width), b.int_type(64));
            if (!decode) {
                if (!target) {
                    return unexpect_loc_error(f, "encoding an array field without a name whose length is not a constant");
                }
                auto r = d().check_count(target, count);
                if (!r) {
                    return r;
                }
                return lowered_field(f, target, nbytes, 0);
            }
            auto buf = d().acquire(f, nbytes, 0);
            if (!buf) {
                return unexpect(std::move(buf.error()));
            }
            auto r = d().allocate(target, arr, count);
            if (!r) {
                return r;
            }
            auto lowered = lowering::lower_field_decode(lc, f, target, *buf, nullref);
            if (!lowered) {
                return unexpect_loc_error(f, "field_io cannot lower this field");
            }
            return d().emit_body(lowered);
        }

        // lowering が組んだ encode の並びから、書く文を除いて検査だけを残す。
        // 書く文 (バッファへの代入と、その値の定義) は失敗しない。
        Node<Body> checks_of(Node<Body> b) {
            auto out = a.make<Body>(b.ref(a).loc());
            for (std::size_t i = 0; i < b.ref(a)->statements.size(); i++) {
                auto s = b.ref(a)->statements[i];
                if (codec_role(s.type()) == CodecRole::check) {
                    out->statements.push_back(s);
                    continue;
                }
                if (auto c = s.as_any<If>()) {  // 腕ごとの検査 (bit 順を target のバイト順で選ぶ群)
                    auto kept = a.make<If>(c.ref(a).loc());
                    bool any = false;
                    for (auto& blk : c.ref(a)->blocks) {
                        auto inner = checks_of(blk.ref(a)->body);
                        any = any || !inner.ref(a)->statements.empty();
                        if (auto cs = blk.as_any<ConditionalStatement>()) {
                            auto arm = a.make<ConditionalStatement>(blk.ref(a).loc());
                            arm->condition = cs.ref(a)->condition;
                            arm->body = inner;
                            kept->blocks.push_back(arm);
                        }
                        else {
                            auto arm = a.make<BodyStatement>(blk.ref(a).loc());
                            arm->body = inner;
                            kept->blocks.push_back(arm);
                        }
                    }
                    if (any) {
                        out->statements.push_back(kept);
                    }
                    continue;
                }
                if (auto loop = s.as_any<Loop>()) {  // 要素ごとの検査 (`[20]u8(0)`)
                    auto inner = checks_of(loop.ref(a)->body);
                    if (!inner.ref(a)->statements.empty()) {
                        auto src = loop.ref(a);
                        auto l = a.make<Loop>(src.loc());
                        l->init = src->init;
                        l->condition = src->condition;
                        l->step = src->step;
                        l->body = inner;
                        out->statements.push_back(l);
                    }
                }
            }
            return out;
        }

        // counting のときに書く文が指すバッファ。文ごと捨てるので綴られない。
        Node<Expr> uncounted_buffer(Node<Field> f) {
            return builder(f).ref(derived_name("out", f));
        }

        // encode で名前の無い field の値。配列に付いた要素ごとの期待値は、全部の要素に入れる。
        expected<Node<Expr>> preset_value(Node<Field> f) {
            auto ex = field_args(a, f).expected;
            auto arr = strip_wrappers(a, f.ref(a)->type).template as_any<ArrayType>();
            auto t = ex ? strip_wrappers(a, ex.ref(a)->type) : Node<Type>{};
            if (!ex || !arr || lowering::is_whole_array_value(lc, t)) {
                return d().preset_target(f);
            }
            auto target = d().temp_target(f);
            auto b = builder(f);
            std::vector<std::pair<std::string, Node<Expr>>> loops;
            Node<Expr> slot = target;
            while (arr) {
                auto n = const_uint(a, tables, arr.ref(a)->length);
                if (!n) {
                    return unexpect_loc_error(f, "expected value on an unnamed array whose length is not a constant");
                }
                auto name = derived_name("p", f, f, loops.empty() ? std::nullopt : std::optional(loops.size()));
                slot = b.index(slot, b.ref(name, b.int_type(64)), arr.ref(a)->element_type);
                loops.emplace_back(name, b.lit(*n));
                arr = strip_wrappers(a, arr.ref(a)->element_type).template as_any<ArrayType>();
            }
            auto body = b.body(b.assign(slot, ex));
            for (auto it = loops.rbegin(); it != loops.rend(); ++it) {
                body = b.body(b.count_loop(it->first, it->second, body));
            }
            auto r = d().emit_body(body);
            if (!r) {
                return unexpect(std::move(r.error()));
            }
            return target;
        }

        // nbytes (式) か fixed_bytes (定数) のどちらか。
        expected<void> lowered_field(Node<Field> f, Node<Expr> target, Node<Expr> nbytes, std::uint64_t fixed_bytes) {
            if (decode) {
                auto buf = d().acquire(f, nbytes, fixed_bytes);
                if (!buf) {
                    return unexpect(std::move(buf.error()));
                }
                auto lowered = lowering::lower_field_decode(lc, f, target, *buf, nullref);
                if (!lowered) {
                    return unexpect_loc_error(f, "field_io cannot lower this field");
                }
                return d().emit_body(lowered);
            }
            if (counting) {
                if (target) {
                    auto lowered = lowering::lower_field_encode(lc, f, target, uncounted_buffer(f), nullref);
                    if (!lowered) {
                        return unexpect_loc_error(f, "field_io cannot lower this field");
                    }
                    auto r = d().emit_body(checks_of(lowered));
                    if (!r) {
                        return r;
                    }
                }
                // 名前の無い field は期待値か 0 を書くので、検査するものが無い。
                return d().count_bytes(nbytes ? nbytes : builder(f).lit(fixed_bytes));
            }
            auto buf = d().declare_out(f, nbytes, fixed_bytes);
            if (!buf) {
                return unexpect(std::move(buf.error()));
            }
            if (!target) {
                auto preset = preset_value(f);
                if (!preset) {
                    return unexpect(std::move(preset.error()));
                }
                target = *preset;
            }
            auto lowered = lowering::lower_field_encode(lc, f, target, *buf, nullref);
            if (!lowered) {
                return unexpect_loc_error(f, "field_io cannot lower this field");
            }
            auto r = d().emit_body(lowered);
            if (!r) {
                return r;
            }
            auto b = builder(f);
            return d().flush(*buf, 0, nbytes ? nbytes : b.lit(fixed_bytes));
        }

        std::vector<Node<Expr>> group_targets(const lowering::BitGroup& g) {
            std::vector<Node<Expr>> out;
            for (auto f : g.fields) {
                out.push_back(target_of(f));
            }
            return out;
        }

        // 群の中の配列の書き先を、要素を読み書きする前に整える口。既定は何もしない
        // (固定長の配列が値として最初から在る言語)。配列が長さを型に持たない言語は、
        // decode で入れ物を作り、encode で長さを確かめる。f は群の field。
        expected<void> prepare_bit_array(Node<Field>, const lowering::FixedArray&, Node<Expr>) {
            return {};
        }

        // 群の中の format の値を、中の field に代入する前に作る口。既定は何もしない
        // (値が最初から在る言語)。
        expected<void> prepare_nested_bits(Node<Type>, Node<Expr>) {
            return {};
        }

        expected<void> prepare_bits(Node<Field> f, Node<Expr> target) {
            if (!decode && !lengths_checked.insert(f.id()).second) {
                return {};
            }
            auto saved = current_field;
            current_field = f;
            auto r = prepare_bits_of(f, f.ref(a)->type, target);
            current_field = saved;
            return r;
        }

        std::set<std::uint32_t> lengths_checked;  // encode で配列の長さを見た field

        // target は type の値。外側から順に整える。
        expected<void> prepare_bits_of(Node<Field> f, Node<Type> type, Node<Expr> target) {
            if (!target) {
                return {};
            }
            auto bare = strip_wrappers(a, type);
            auto b = builder(f);
            if (auto arr = lowering::fixed_array(lc, type)) {
                auto r = d().prepare_bit_array(f, *arr, target);
                auto elem = arr->type.ref(a)->element_type;
                auto inner = strip_wrappers(a, elem);
                if (inner.template as_any<ArrayType>() || inner.template as_any<StructType>()) {
                    for (std::size_t i = 0; r && i < arr->count; i++) {
                        r = prepare_bits_of(f, elem, b.index(target, b.lit(i), elem));
                    }
                }
                return r;
            }
            auto st = bare.template as_any<StructType>();
            auto fmt = st ? st.ref(a)->base.template as_any<Format>() : Node<Format>{};
            if (!fmt) {
                return {};
            }
            if (decode) {
                auto r = d().prepare_nested_bits(type, target);
                if (!r) {
                    return r;
                }
            }
            for (auto& s : fmt.ref(a)->body.ref(a)->statements) {
                auto inner = s.template as_any<Field>();
                if (!inner || name_of(a, inner).empty()) {
                    continue;
                }
                const lowering::BitStep path[] = {{.field = f}, {.field = inner}};
                auto r = prepare_bits_of(f, inner.ref(a)->type, lowering::nested_bit_ref(lc, path, target));
                if (!r) {
                    return r;
                }
            }
            return {};
        }

        // 群の一員 (名前のある field) の値を指す式。
        Node<Expr> member_ref(const lowering::BitGroupMember& m) {
            if (!m.path.empty()) {
                return lowering::nested_bit_ref(lc, m.path, lowering::field_ref(lc, m.path.front().field));
            }
            auto ref = lowering::field_ref(lc, m.field);
            if (!m.element) {
                return ref;
            }
            auto b = builder(m.field);
            return b.index(ref, b.lit(*m.element), m.type);
        }

        expected<void> flat_group(const lowering::BitGroup& g) {
            auto first = g.fields.front();
            auto n = g.bits / 8;
            auto targets = group_targets(g);
            for (std::size_t i = 0; i < g.fields.size(); i++) {
                auto r = prepare_bits(g.fields[i], targets[i]);
                if (!r) {
                    return r;
                }
            }
            if (decode) {
                auto buf = d().acquire(first, nullref, n);
                if (!buf) {
                    return unexpect(std::move(buf.error()));
                }
                auto lowered = lowering::lower_bit_group_decode(lc, g, targets, *buf, nullref);
                if (!lowered) {
                    return unexpect_loc_error(first, "cannot lower the bit group");
                }
                return d().emit_body(lowered);
            }
            if (counting) {
                auto lowered = lowering::lower_bit_group_encode(lc, g, targets, uncounted_buffer(first), nullref);
                if (!lowered) {
                    return unexpect_loc_error(first, "cannot lower the bit group");
                }
                auto r = d().emit_body(checks_of(lowered));
                if (!r) {
                    return r;
                }
                return d().count_bytes(builder(first).lit(n));
            }
            auto buf = d().declare_out(first, nullref, n);
            if (!buf) {
                return unexpect(std::move(buf.error()));
            }
            auto lowered = lowering::lower_bit_group_encode(lc, g, targets, *buf, nullref);
            if (!lowered) {
                return unexpect_loc_error(first, "cannot lower the bit group");
            }
            auto r = d().emit_body(lowered);
            if (!r) {
                return r;
            }
            return d().flush(*buf, 0, builder(first).lit(n));
        }

        // 分岐を跨ぐ群のバッファ。群の先頭の field の位置で 1 度だけ宣言する
        // (腕の中から使うので、分岐より外に要る)。
        Node<Expr> routed_buffer(std::size_t group) {
            auto first = layout.routed[group].fields.front().field;
            return builder(first).ref(derived_name("group", first));
        }

        // 経路で位置が変わる群 (dynamic) の、群の先頭からのビット位置を持つ変数。
        Node<Expr> routed_position(std::size_t group) {
            auto first = layout.routed[group].fields.front().field;
            auto b = builder(first);
            return b.ref(derived_name("bitpos", first), b.int_type(64));
        }

        expected<void> routed_begin(std::size_t group) {
            auto& g = layout.routed[group];
            if (g.dynamic) {
                auto b = builder(g.fields.front().field);
                auto r = d().emit_body(b.body(b.define(derived_name("bitpos", g.fields.front().field), b.cast(b.int_type(64), b.lit(0)))));
                if (!r) {
                    return r;
                }
            }
            if (counting) {
                return {};
            }
            return d().declare_group_buffer(routed_buffer(group), g.max_bytes);
        }

        // 群の field を読む / 書く。経路で位置が変わる field は、位置の変数の値で
        // 載せた位置のどれかを選ぶ (位置ごとの形は静的)。
        expected<void> routed(std::size_t group, std::size_t member) {
            auto& g = layout.routed[group];
            auto f = g.fields[member].field;
            // 載せた位置ごとに 1 組。bit の配列は 1 組に要素の数だけ入る。
            std::map<std::size_t, std::vector<std::size_t>> places;
            for (std::size_t i = 0; i < g.fields.size(); i++) {
                if (g.fields[i].field == f) {
                    places[g.fields[i].field_offset].push_back(i);
                }
            }
            auto target = target_of(f);
            auto prepared = prepare_bits(f, target);
            if (!prepared) {
                return prepared;
            }
            if (places.size() == 1) {
                return routed_at(group, places.begin()->second, target);
            }
            auto b = builder(f);
            std::size_t k = 0;
            for (auto& [offset, members] : places) {
                Node<Expr> cond;
                if (k + 1 < places.size()) {
                    cond = b.bin(BinaryOp::equal, routed_position(group), b.lit(offset), b.bool_type());
                }
                auto r = d().branch_arm(cond, k == 0);
                if (!r) {
                    return r;
                }
                r = routed_at(group, members, target);
                if (!r) {
                    return r;
                }
                k++;
            }
            return d().branch_end();
        }

        // members は 1 つの field の、1 つの位置での並び (bit の配列なら要素の順)。
        expected<void> routed_at(std::size_t group, const std::vector<std::size_t>& members, Node<Expr> target) {
            auto& g = layout.routed[group];
            if (g.dynamic) {
                // 読み書きの前に位置を進めておく (この後に分岐を出て合流する field が使う)。
                auto& last = g.fields[members.back()];
                auto b = builder(last.field);
                auto r = d().emit_body(b.body(b.assign(routed_position(group), b.cast(b.int_type(64), b.lit(last.offset + last.bits)))));
                if (!r) {
                    return r;
                }
            }
            for (auto m : members) {
                auto r = routed_member(group, m, target);
                if (!r) {
                    return r;
                }
            }
            return {};
        }

        expected<void> routed_member(std::size_t group, std::size_t member, Node<Expr> target) {
            auto& g = layout.routed[group];
            auto& f = g.fields[member];
            auto b = builder(f.field);
            auto buf = routed_buffer(group);
            if (decode) {
                if (f.fetch_to > f.fetch_from) {
                    auto r = d().fetch_into(buf, f.fetch_from, f.fetch_to - f.fetch_from);
                    if (!r) {
                        return r;
                    }
                }
                auto lowered = lowering::lower_routed_bit_decode(lc, g, member, target, buf, nullref);
                if (!lowered) {
                    return unexpect_loc_error(f.field, "cannot lower the bit group across a branch");
                }
                return d().emit_body(lowered);
            }
            auto lowered = lowering::lower_routed_bit_encode(lc, g, member, target, buf, nullref);
            if (!lowered) {
                return unexpect_loc_error(f.field, "cannot lower the bit group across a branch");
            }
            auto r = d().emit_body(counting ? checks_of(lowered) : lowered);
            if (!r) {
                return r;
            }
            if (f.flush_to > f.flush_from) {
                if (counting) {
                    return d().count_bytes(b.lit(f.flush_to - f.flush_from));
                }
                return d().flush(buf, f.flush_from, b.lit(f.flush_to - f.flush_from));
            }
            return {};
        }

        // --- 手書きの encode / decode (fn) ------------------------------------
        //
        // `fn decode():` / `fn encode():` の本体を文の並びのまま綴る。言語に依らない
        // 部分はここで決める:
        //
        //   入出力の呼び出し (input.get() / input.get(T) / output.put(x)) は文の
        //   前に出し、式の中ではその結果の名前を読む。式の中の評価順は言語ごとに
        //   違うので任せない (lowering/stream_io.hpp と同じ理由)
        //   `xs[xs.length] = v` は末尾に足す
        //   式だけの文 (`i + 1 == labels.length`) は検査 (ADR 0033)
        //
        // 綴りの口: stream_get / stream_put / append_element / loop_begin /
        // range_begin / loop_end / flow (break / continue / return)。

        expected<void> run_custom(Node<Function> fn, bool dec) {
            decode = dec;
            current_field = nullref;
            current_fn = dec ? "decode" : "encode";
            current_format = fn.ref(a)->belong.as_any<Format>();
            routed_started.clear();
            consumed.clear();
            run_tails.clear();
            return fn_body(fn.ref(a)->body);
        }

        expected<void> fn_body(Node<Body> b) {
            if (!b) {
                return {};
            }
            for (auto& s : b.ref(a)->statements) {
                auto r = fn_statement(s);
                if (!r) {
                    return r;
                }
            }
            return {};
        }

        bool is_stream_call(Node<Expr> e, SpecialLiteralKind kind, std::string_view member) {
            return nast::is_stream_call(a, e, kind, member);
        }

        // 手書きの fn の中で通った input.endian の指定。順の変数 (endian<id>) はここで作る。
        std::set<std::uint32_t> fn_orders;

        // `input.get(T)` / `output.put(v)` を 1 つの値として読み書きする形。field は bind の
        // EndianScope が付けた物 (型と、その位置の順を持つ)。バイトと format では空。
        struct StreamValue {
            Node<Field> field;
            lowering::ScalarShape shape;
        };

        expected<std::optional<StreamValue>> stream_value(Node<Call> call) {
            auto* sf = tables.template table<StreamField>().get(call);
            if (!sf) {
                return std::nullopt;
            }
            auto shape = lowering::scalar_shape(lc, sf->field, sf->field.ref(a)->type);
            if (!shape) {
                return unexpect_loc_error(call, "{}: input.get and output.put take numbers and enums of whole bytes (at most 64 bits), and formats",
                                          unparse_node(a, sf->field.ref(a)->type));
            }
            if (shape->dynamic_order && shape->bytes > 1 && !fn_orders.contains(shape->dynamic_order.id())) {
                return unexpect_loc_error(call, "the byte order is decided at run time outside of this function; set input.endian in the function, or write the order in the type");
            }
            return StreamValue{sf->field, *shape};
        }

        // root の中の input.get(...) を、現れる順に文の前へ出す。
        expected<void> hoist_gets(NodeAny root) {
            if (!root) {
                return {};
            }
            std::vector<Node<Call>> calls;
            visit_all(a, root, [&](NodeAny n) {
                if (n.as_any<Body>()) {
                    return false;  // 入れ子の文は自分の番で出す
                }
                // Cast は同じ Arguments を base (Call) からも指すので、同じ呼び出しに
                // 2 度当たる。1 度だけ出す。
                if (auto c = n.as_any<Call>(); c && is_stream_call(c, SpecialLiteralKind::input_, "get") &&
                                                std::find(calls.begin(), calls.end(), c) == calls.end()) {
                    calls.push_back(c);
                }
                return true;
            });
            for (auto c : calls) {
                auto r = d().stream_get(c);
                if (!r) {
                    return r;
                }
            }
            return {};
        }

        // `xs[xs.length] = v` の xs。そうでなければ null。
        Node<Expr> append_target(Node<Assign> as) {
            auto ix = strip_paren(a, as.ref(a)->assignee).as_any<Index>();
            if (!ix) {
                return nullref;
            }
            auto len = strip_paren(a, ix.ref(a)->index).as_any<MemberAccess>();
            if (!len || ident_text(a, len.ref(a)->member) != "length") {
                return nullref;
            }
            if (unparse_node(a, len.ref(a)->base) != unparse_node(a, ix.ref(a)->base)) {
                return nullref;
            }
            return ix.ref(a)->base;
        }

        // ---- 分岐の中の field への代入 (rebrgen の ADR 0065) ----
        //
        // 条件が選ぶ腕を (無ければ) 作って、その腕の field に書く。field を持つ腕が選ばれて
        // いなければ失敗する。値は先に 1 度だけ計算する。

        // f (binder が合成した UnionType の field) になる、腕の中の field。
        std::vector<Node<Field>> arm_fields(Node<Field> f) {
            std::vector<Node<Field>> out;
            std::vector<Node<Field>> stack{f};
            while (!stack.empty()) {
                auto cur = stack.back();
                stack.pop_back();
                auto u = cur.ref(a)->type.template as_any<UnionType>();
                if (!u) {
                    out.push_back(cur);
                    continue;
                }
                for (auto& cand : u.ref(a)->candidates) {
                    if (auto cf = cand.ref(a)->field) {
                        stack.push_back(cf);
                    }
                }
            }
            return out;
        }

        // 代入先 `x` / `x[i]` / `x.y` の x が分岐の中の field なら、それ。
        Node<Field> stored_union(Node<Expr> target) {
            for (;;) {
                target = strip_paren(a, target);
                Node<Ident> name;
                Node<Expr> base;
                if (auto ix = target.as_any<Index>()) {
                    base = ix.ref(a)->base;
                }
                else if (auto m = target.as_any<MemberAccess>()) {
                    base = m.ref(a)->base;
                    name = m.ref(a)->member;
                }
                else if (auto r = target.as_any<Reference>()) {
                    name = r.ref(a)->name;
                }
                if (name && (!base || strip_paren(a, base).template as_any<Self>())) {
                    auto* res = tables.template table<Resolution>().get(name);
                    auto f = res ? res->target.template as_any<Field>() : Node<Field>{};
                    return f && f.ref(a)->type.template as_any<UnionType>() ? f : Node<Field>{};
                }
                if (!base) {
                    return nullref;
                }
                target = base;
            }
        }

        // target の中の分岐の field を、腕の field f に替えた式。f がその形で使えなければ null。
        Node<Expr> store_target(Node<Expr> target, Node<Field> f) {
            target = strip_paren(a, target);
            if (auto ix = target.as_any<Index>()) {
                auto base = store_target(ix.ref(a)->base, f);
                if (!base || !strip_wrappers(a, base.ref(a)->type).template as_any<ArrayType>()) {
                    return nullref;
                }
                return builder(target).index(base, ix.ref(a)->index, target.ref(a)->type);
            }
            if (auto m = target.as_any<MemberAccess>(); m && !strip_paren(a, m.ref(a)->base).template as_any<Self>()) {
                auto base = store_target(m.ref(a)->base, f);
                auto* res = tables.template table<Resolution>().get(m.ref(a)->member);
                auto member = res ? res->target.template as_any<Field>() : Node<Field>{};
                if (!base || !member || format_of(a, base.ref(a)->type) != member.ref(a)->belong.template as_any<Format>()) {
                    return nullref;
                }
                auto n = a.template make<MemberAccess>(target.ref(a).loc());
                n->base = base;
                n->member = m.ref(a)->member;
                n->type = target.ref(a)->type;
                return n;
            }
            return lowering::field_ref(lc, f);
        }

        // value を f に入れられるか。整数どうしは f の幅に変換する。入らなければ null。
        Node<Expr> store_value(Node<Expr> value, Node<Type> to) {
            auto from = value.ref(a)->type;
            if (format_of(a, from) != format_of(a, to)) {
                return nullref;
            }
            auto l = strip_wrappers(a, to);
            auto r = from ? strip_wrappers(a, from) : Node<Type>{};
            if (l.template as_any<IntType>() && r && (r.template as_any<IntType>() || r.template as_any<IntLiteralType>())) {
                return builder(value).cast(to, value);
            }
            return value;
        }

        // 腕の中での代入。空なら、この腕の field には入らない。
        using Stores = std::function<expected<void>()>;

        expected<void> union_store(Node<Assign> as, Node<Field> field, Node<Expr> append) {
            auto r = as.ref(a);
            auto target = append ? append : r->assignee;
            const bool whole = !strip_paren(a, target).template as_any<Index>() && stored_whole(target);
            auto leaves = arm_fields(field);
            auto value = r->value;
            auto b = builder(as);
            if (r->op != BinaryOp::assign) {
                // 計算は、全部の腕が収まる型で行う。
                auto type = r->assignee.ref(a)->type;
                if (whole) {
                    std::size_t bits = 0;
                    bool is_signed = false;
                    for (auto f : leaves) {
                        auto it = strip_wrappers(a, f.ref(a)->type).template as_any<IntType>();
                        if (!it) {
                            return unexpect_loc_error(as, "{} is not an integer in every case of the branch", name_of(a, field));
                        }
                        bits = std::max(bits, std::size_t(it.ref(a)->bit_size));
                        is_signed = is_signed || it.ref(a)->is_signed;
                    }
                    type = b.int_type(bits, is_signed);
                }
                auto op = compound_op(r->op);
                if (!op) {
                    return unexpect_loc_error(as, "{} to a field in a branch", to_string(r->op, 1));
                }
                value = b.bin(*op, r->assignee, value, type);
            }
            auto name = derived_name("value", as);
            auto def = b.define(name, value);
            if (auto ok = d().emit_statement(def); !ok) {
                return ok;
            }
            auto kept = b.ref(name, value.ref(a)->type);
            auto format = current_format;
            auto holder = holding_branch(format.ref(a)->body, leaves);
            if (!holder) {
                return unexpect_loc_error(as, "cannot find the branch that holds {}", name_of(a, field));
            }
            return store_arms(holder, field, leaves, [&](Node<Field> f) -> expected<Stores> {
                auto to = store_target(target, f);
                if (!to) {
                    return Stores{};
                }
                auto elem = to.ref(a)->type;
                if (append) {
                    auto arr = strip_wrappers(a, elem).template as_any<ArrayType>();
                    if (!arr) {
                        return Stores{};
                    }
                    elem = arr.ref(a)->element_type;
                }
                auto v = whole || append ? store_value(kept, elem) : kept;
                if (!v) {
                    return Stores{};
                }
                return Stores{[this, to, v, append, loc = as.ref(a).loc()]() -> expected<void> {
                    return append ? d().append_element(to, v) : d().emit_statement(Builder{a, loc}.assign(to, v));
                }};
            });
        }

        // target が分岐の field そのもの (`x` / `self.x`) か。
        bool stored_whole(Node<Expr> target) {
            target = strip_paren(a, target);
            auto m = target.as_any<MemberAccess>();
            return target.as_any<Reference>() || (m && strip_paren(a, m.ref(a)->base).template as_any<Self>());
        }

        // leaves のどれかを (腕の中の分岐も含めて) 持つ、b の直下の分岐。
        Node<ConditionalExpr> holding_branch(Node<Body> b, const std::vector<Node<Field>>& leaves) {
            for (auto& s : b.ref(a)->statements) {
                auto c = s.template as_any<ConditionalExpr>();
                if (!c) {
                    continue;
                }
                for (auto& blk : c.ref(a)->blocks) {
                    if (direct_field(blk.ref(a)->body, leaves) || holding_branch(blk.ref(a)->body, leaves)) {
                        return c;
                    }
                }
            }
            return nullref;
        }

        Node<Field> direct_field(Node<Body> b, const std::vector<Node<Field>>& leaves) {
            for (auto& s : b.ref(a)->statements) {
                if (auto f = s.template as_any<Field>(); f && std::find(leaves.begin(), leaves.end(), f) != leaves.end()) {
                    return f;
                }
            }
            return nullref;
        }

        template <class Store>
        expected<void> store_arms(Node<ConditionalExpr> c, Node<Field> field, const std::vector<Node<Field>>& leaves, Store&& store) {
            if (lowering::is_trial_match(a, c)) {
                return unexpect_loc_error(c, "a match with several default cases is not supported yet");
            }
            auto original = c;
            if (auto m = c.as_any<Match>()) {
                auto lowered = lowering::lower_match(lc, m);
                if (!lowered) {
                    return unexpect_loc_error(c, "cannot lower match to if");
                }
                c = lowered;
            }
            if (auto r = checks().check_conditions(c); !r) {
                return r;
            }
            bool first = true;
            bool has_else = false;
            for (auto& blk : c.ref(a)->blocks) {
                Node<Expr> cond;
                if (auto cs = blk.template as_any<ConditionalStatement>(); cs && !is_default_cond(a, cs.ref(a)->condition)) {
                    cond = cs.ref(a)->condition;
                }
                auto arm = blk.ref(a)->body;
                enter_arm(original, blk);
                if (auto r = d().branch_arm(cond, first); !r) {
                    return r;
                }
                first = false;
                has_else = has_else || !cond;
                auto f = direct_field(arm, leaves);
                auto inner = f ? Node<ConditionalExpr>{} : holding_branch(arm, leaves);
                Stores stores;
                if (f) {
                    auto r = store(f);
                    if (!r) {
                        return unexpect(std::move(r.error()));
                    }
                    stores = std::move(*r);
                }
                if (!stores && !inner) {
                    d().store_absent(field);
                    continue;
                }
                if (auto r = d().arm_ensure(arm); !r) {
                    return r;
                }
                if (auto r = inner ? store_arms(inner, field, leaves, store) : stores(); !r) {
                    return r;
                }
                d().arm_leave(arm);
            }
            if (!has_else) {
                if (auto r = d().branch_arm(nullref, false); !r) {
                    return r;
                }
                d().store_absent(field);
            }
            return d().branch_end();
        }

        expected<void> fn_statement(Node<Statement> s) {
            hoisted.clear();
            switch (codec_role(s.type())) {
                case CodecRole::branch:
                    return fn_branch(s.as_any<ConditionalExpr>());
                case CodecRole::loop:
                    return fn_loop(s);
                case CodecRole::flow:
                    return d().flow(s);
                case CodecRole::assign: {
                    auto as = s.as_any<Assign>();
                    auto r = hoist_gets(as.ref(a)->value);
                    if (!r) {
                        return r;
                    }
                    if (r = check_reads(s); !r) {
                        return r;
                    }
                    auto base = append_target(as);
                    if (auto f = decode ? stored_union(base ? base : as.ref(a)->assignee) : Node<Field>{}) {
                        return union_store(as, f, base);
                    }
                    if (base) {
                        return d().append_element(base, as.ref(a)->value);
                    }
                    return d().emit_statement(s);
                }
                case CodecRole::define: {
                    auto r = hoist_gets(s.as_any<VariableDefinition>().ref(a)->value);
                    if (!r) {
                        return r;
                    }
                    if (r = check_reads(s); !r) {
                        return r;
                    }
                    return d().emit_statement(s);
                }
                case CodecRole::check:
                case CodecRole::error: {
                    auto r = hoist_gets(s);
                    if (!r) {
                        return r;
                    }
                    if (r = check_reads(s); !r) {
                        return r;
                    }
                    return d().emit_statement(s);
                }
                case CodecRole::directive: {
                    auto so = s.as_any<SpecifyOrder>();
                    if (!so) {
                        return {};
                    }
                    auto r = hoist_gets(s);
                    if (!r) {
                        return r;
                    }
                    if (r = check_reads(s); !r) {
                        return r;
                    }
                    fn_orders.insert(so.id());
                    return d().directive(s);
                }
                case CodecRole::declaration:
                    return {};
                case CodecRole::expression:
                    return fn_expression(s.as_any<Expr>());
                case CodecRole::field: {
                    // `:"<"` は値を持たない: その場で読んで比べる / 書く。値を持つ field は
                    // format の field ではないので、置き場所が無い。
                    auto f = s.as_any<Field>();
                    auto args = field_args(a, f);
                    if (name_of(a, f).empty() && !args.named && !args.positional &&
                        lowering::literal_bytes(lc, strip_wrappers(a, f.ref(a)->type))) {
                        return field(f);
                    }
                    return unexpect_loc_error(s, "field inside a custom encode / decode function that is not a string literal");
                }
                case CodecRole::not_statement:
                    break;
            }
            return unexpect_loc_error(s, "{} cannot stand as a statement", kind_text(s.type()));
        }

        expected<void> fn_branch(Node<ConditionalExpr> c) {
            std::optional<expected<void>> bad;
            visit_all(a, c, [&](NodeAny n) {
                if (n.as_any<Body>()) {
                    return false;
                }
                if (auto call = n.as_any<Call>(); call && is_stream_call(call, SpecialLiteralKind::input_, "get")) {
                    bad = unexpect_loc_error(n, "input.get() inside a branch condition");
                }
                return !bad;
            });
            if (bad) {
                return *bad;
            }
            auto original = c;
            if (auto m = c.as_any<Match>()) {
                auto lowered = lowering::lower_match(lc, m);
                if (!lowered) {
                    return unexpect_loc_error(c, "cannot lower match to if");
                }
                c = lowered;
            }
            if (auto r = checks().check_conditions(c); !r) {
                return r;
            }
            bool first = true;
            for (auto& blk : c.ref(a)->blocks) {
                Node<Expr> cond;
                if (auto cs = blk.as_any<ConditionalStatement>(); cs && !is_default_cond(a, cs.ref(a)->condition)) {
                    cond = cs.ref(a)->condition;
                }
                enter_arm(original, blk);
                auto r = d().branch_arm(cond, first);
                if (!r) {
                    return r;
                }
                first = false;
                r = fn_body(blk.ref(a)->body);
                if (!r) {
                    return r;
                }
            }
            return first ? expected<void>{} : d().branch_end();
        }

        // 読み書きの無い、計算だけのループ。fn の中と同じ文で綴る。
        expected<void> calculating_loop(Node<Statement> s) {
            NodeAny bad;
            std::string_view what;
            auto refuse = [&](NodeAny n, std::string_view text) {
                bad = n;
                what = text;
            };
            visit_all(a, s, [&](NodeAny n) {
                if (bad) {
                    return false;
                }
                if (n.as_any<Field>()) {
                    refuse(n, "a field");
                }
                else if (n.as_any<Return>()) {
                    refuse(n, "return");
                }
                else if (n.as_any<SpecifyOrder>()) {
                    refuse(n, "an order");
                }
                else if (n.as_any<NamedBodyStatement>()) {
                    refuse(n, "a declaration");
                }
                else if (auto call = n.as_any<Call>(); call && (is_stream_call(call, SpecialLiteralKind::input_, "get") ||
                                                                is_stream_call(call, SpecialLiteralKind::output_, "put"))) {
                    refuse(n, "input.get / output.put");
                }
                else if (auto as = n.as_any<Assign>()) {
                    if (append_target(as)) {
                        refuse(n, "an append to an array");
                    }
                    else if (stored_union(as.ref(a)->assignee)) {
                        refuse(n, "a store to a field in a branch");
                    }
                }
                return !bad;
            });
            if (bad) {
                return unexpect_loc_error(bad, "{} in this loop is not supported yet (only calculation)", what);
            }
            return d().local_loop(s);
        }

        expected<void> fn_loop(Node<Statement> s) {
            Node<Body> body;
            if (auto loop = s.as_any<Loop>()) {
                auto r = loop.ref(a);
                if (loop_init(a, loop) || r->step) {
                    return calculating_loop(s);
                }
                auto cond = r->condition;
                WhyFails fails{a, tables, native_float_cast};
                fails.expression(cond);
                auto b = d().loop_begin(fails.why ? Node<Expr>{} : cond);
                if (b && fails.why) {
                    // 条件は回るたびに調べる。
                    b = check_reads(cond);
                    if (b) {
                        b = d().branch_arm(builder(cond).not_(cond, builder(cond).bool_type()), true);
                    }
                    if (b) {
                        b = d().flow(a.make<Break>(loop.ref(a).loc()));
                    }
                    if (b) {
                        b = d().branch_end();
                    }
                }
                if (!b) {
                    return b;
                }
                body = r->body;
            }
            else if (auto range = s.as_any<RangeLoop>()) {
                auto b = check_reads(range.ref(a)->binding.ref(a)->value);
                if (b) {
                    b = d().range_begin(range.ref(a)->binding);
                }
                if (!b) {
                    return b;
                }
                body = range.ref(a)->body;
            }
            else {
                return unexpect_loc_error(s, "{} is not a known loop", kind_text(s.type()));
            }
            auto body_r = fn_body(body);
            if (!body_r) {
                return body_r;
            }
            return d().loop_end();
        }

        // output.put(x) の x が入るか。field や配列の要素をそのまま書くなら field と同じ検査、定数は
        // 生成の時に断る。計算した値は見ない (計算の幅で値が変わるので、ここで決めない)。
        expected<void> check_put(Node<Call> call, Node<Expr> value) {
            auto* sf = tables.template table<StreamField>().get(call);
            auto type = sf ? strip_wrappers(a, sf->field.ref(a)->type) : Node<Type>{};
            auto it = type ? type.template as_any<IntType>() : Node<IntType>{};
            if (auto v = const_int(a, tables, value); v && (it || !type)) {
                std::size_t bits = it ? it.ref(a)->bit_size : 8;
                bool is_signed = it && it.ref(a)->is_signed;
                if (bits <= 64 && wrap_const(*v, bits, is_signed) != *v) {
                    return unexpect_loc_error(value, "{} does not fit in the {} output.put writes", v->text(),
                                              it ? (is_signed ? "i" : "u") + std::to_string(bits) : std::string("byte"));
                }
                return {};
            }
            auto e = strip_paren(a, value);
            auto place = e;
            while (auto ix = sf ? place.template as_any<Index>() : Node<Index>{}) {
                place = strip_paren(a, ix.ref(a)->base);
            }
            Node<Ident> name;
            if (auto ref = place.template as_any<Reference>()) {
                name = ref.ref(a)->name;
            }
            else if (auto m = place.template as_any<MemberAccess>()) {
                name = m.ref(a)->member;
            }
            auto* res = name ? tables.template table<Resolution>().get(name) : nullptr;
            auto f = res ? res->target.template as_any<Field>() : Node<Field>{};
            if (!f || no_range_check) {
                return {};
            }
            auto checked = f;
            if (sf) {
                checked = sf->field;  // 値の型を持つ方。f は配列のことがある
            }
            else {
                it = strip_wrappers(a, f.ref(a)->type).template as_any<IntType>();
            }
            auto outer = std::exchange(current_field, f);  // 文言に field の名前を出す
            expected<void> r;
            if (it) {
                r = d().width_check(checked, e, 0, it.ref(a)->bit_size, it.ref(a)->is_signed);
            }
            else if (auto fl = type ? type.template as_any<FloatType>() : Node<FloatType>{}) {
                r = d().float_width_check(checked, e, 0, fl.ref(a)->bit_size);
            }
            current_field = outer;
            return r;
        }

        // 式だけの文: output.put(x) / 読み捨ての input.get() / それ以外は値を捨てる文 (body の同じ所と同じ)。
        expected<void> fn_expression(Node<Expr> e) {
            if (auto call = e.as_any<Call>()) {
                if (is_stream_call(call, SpecialLiteralKind::output_, "put")) {
                    auto args = call.ref(a)->arguments.ref(a);
                    if (args && !args->arguments.empty()) {
                        auto value = args->arguments[0].ref(a)->value;
                        auto r = hoist_gets(value);
                        if (!r) {
                            return r;
                        }
                        r = check_reads(value);
                        if (r) {
                            r = check_put(call, value);
                        }
                        if (!r) {
                            return r;
                        }
                    }
                    return d().stream_put(call);
                }
                if (is_stream_call(call, SpecialLiteralKind::input_, "get")) {
                    return d().stream_get(call);
                }
            }
            if (!has_call(a, e)) {
                return {};
            }
            auto r = hoist_gets(e);
            if (r) {
                r = check_reads(e);
            }
            return r ? d().emit_statement(e) : r;
        }

        // --- 分岐 ------------------------------------------------------------

        // branch_arm の前に、元の分岐と腕の body を cur_branch / cur_arm に入れる。
        // 腕の中の分岐が書き換えるので、腕ごとに入れ直す。
        void enter_arm(Node<ConditionalExpr> original, Node<BodyStatement> blk) {
            cur_branch = original;
            cur_arm = blk.ref(a)->body;
        }

        expected<void> branch(Node<ConditionalExpr> cond) {
            if (lowering::is_trial_match(a, cond)) {
                return unexpect_loc_error(cond, "a match with several default cases is not supported yet");
            }
            auto original = cond;
            for (std::size_t i = 0; i < layout.routed.size(); i++) {
                if (layout.routed[i].opens_in == cond && routed_started.insert(i).second) {
                    auto r = d().routed_begin(i);
                    if (!r) {
                        return r;
                    }
                }
            }
            if (auto m = cond.as_any<Match>()) {
                auto lowered = lowering::lower_match(lc, m);
                if (!lowered) {
                    return unexpect_loc_error(cond, "cannot lower match to if");
                }
                cond = lowered;
            }
            if (current_fn.empty()) {
                hoisted.clear();
                auto r = checks().check_conditions(cond);
                if (!r) {
                    return r;
                }
            }
            bool first = true;
            bool has_else = false;
            for (auto& blk : cond.ref(a)->blocks) {
                Node<Expr> c;
                if (auto cs = blk.as_any<ConditionalStatement>(); cs && !is_default_cond(a, cs.ref(a)->condition)) {
                    c = cs.ref(a)->condition;
                }
                enter_arm(original, blk);
                auto r = d().branch_arm(c, first);
                if (!r) {
                    return r;
                }
                first = false;
                has_else = has_else || !c;
                r = d().arm_begin(blk.ref(a)->body);
                if (!r) {
                    return r;
                }
                r = body(blk.ref(a)->body);
                if (!r) {
                    return r;
                }
                d().arm_leave(blk.ref(a)->body);
            }
            if (!first) {
                if (!has_else) {
                    auto r = d().no_arm(original);
                    if (!r) {
                        return r;
                    }
                }
                return d().branch_end();
            }
            return {};
        }
    };

}  // namespace brgen::nast::backend::codec
