/*license*/
#pragma once
// wirespec の式の値と、整数の計算。
//
// wirespec の式は型の無いまま C に写るので、桁と符号は C の規則で決まる (wirespec 0.4.2)。
// 結果が C の型に収まらない計算 (`u16 << 16`、`u32 + u32`) は、片方を 64 bit に直してから行う。
// 64 bit に直す書き方は `x & 0x7fffffffffffffff` (0xffffffff より大きい数は C で ULL になる)。
#include "../../backend/declarative.hpp"

#include <array>
#include <cstdint>
#include <limits>

namespace brgen::nast::backend::wirespec {
    using namespace declarative;

    // 式の C での型。uns_long は 0xffff より大きい数で、幅は環境による。
    enum class CType {
        int_,
        u32,
        uns_long,
        i64,
        u64,
    };

    struct Val {
        enum class K {
            int_,
            bool_,
            bytes,    // path か data
            array,    // path
            struct_,  // path
            none,
        };
        std::string text;  // bytes / array / struct_ は、根からの道 (`header.name`)
        K k = K::int_;
        int prec = prec_atom;
        Wide lo = 0;
        Wide hi = 0;
        CType type = CType::int_;
        std::optional<std::string> data = std::nullopt;  // 文字列の定数
        bool traps = false;    // 読まなくてよい時に計算すると落ちうる (0 での割り算)
        bool modular = false;  // 2^64 で回った値。型の幅で切るまで、比べたり割ったりできない

        bool operator==(const Val&) const = default;

        static Val truth(std::string text, int prec) {
            return Val{std::move(text), K::bool_, prec, 0, 1};
        }
    };

    inline constexpr std::uint64_t max_literal = std::numeric_limits<std::int64_t>::max();

    // 数。0xffff までは int になる。負の数は `(-5)`、大きい負の数は int だけで組む。
    inline std::optional<Val> number(Wide n, std::string_view spelled = {}) {
        Val v{.lo = n, .hi = n};
        if (n >= 0) {
            v.text = spelled.empty() ? decimal(n) : std::string(spelled);
            v.type = n <= 0xffff ? CType::int_ : n <= 0xffffffff ? CType::uns_long : CType::u64;
            if (n > Wide(max_literal)) {
                // lexer は 64 bit の符号つきまでしか読まない
                const auto rest = n - Wide(max_literal);
                v.text = "0x7fffffffffffffff + " + (rest <= Wide(max_literal) ? decimal(rest) : "0x7fffffffffffffff + 1");
                v.prec = prec_arith;
            }
            return v;
        }
        const Wide m = -n;
        if (m > power(31) - 1) {
            return std::nullopt;
        }
        v.text = m <= 0xffff ? "-" + decimal(m) : std::format("-{} * 65535 - {}", decimal(m / 65535), decimal(m % 65535));
        v.prec = prec_arith;
        return v;
    }

    inline Val as_int(Val v) {
        if (v.k == Val::K::bool_) {
            v.k = Val::K::int_;
            if (v.text == "true" || v.text == "false") {
                v = *number(v.text == "true");
            }
        }
        return v;
    }

    inline bool fits_int(Wide lo, Wide hi) {
        return lo >= -power(31) && hi < power(31);
    }

    // 2^64 で回る計算のために、C の型を 64 bit の符号なしにする。
    inline Val as_u64(Val v) {
        if (v.type == CType::u64) {
            return v;
        }
        v.text = place(v, prec_atom) + (v.lo >= 0 ? " & 0x7fffffffffffffff" : " + 0x100000000 - 0x100000000");
        v.prec = prec_arith;
        v.type = CType::u64;
        v.modular = v.lo < 0;
        return v;
    }

    inline std::string mask_text(std::size_t bits) {
        return std::format("0x{:x}", (std::uint64_t(1) << bits) - 1);
    }

    // 値の範囲が型に収まらないなら、型の幅で回す。符号つきで収まらない物は modular のまま残る。
    inline Val wrapped(Val v, std::size_t bits, bool is_signed) {
        if (v.k != Val::K::int_ || bits == 0 || bits > 64) {
            return v;
        }
        const Wide lo = is_signed ? -power(bits - 1) : 0;
        const Wide hi = (is_signed ? power(bits - 1) : power(bits)) - 1;
        if (!v.modular && lo <= v.lo && v.hi <= hi) {
            return v;
        }
        if (is_signed) {
            v.modular = true;
            v.lo = lo;
            v.hi = hi;
            return v;
        }
        if (!v.modular) {
            v = v.lo < 0 || bits == 64 ? as_u64(v) : v;
        }
        if (bits < 64) {
            v.text = place(v, prec_atom) + " & " + mask_text(bits);
            v.prec = prec_arith;
        }
        v.modular = false;
        v.lo = 0;
        v.hi = hi;
        return v;
    }

    inline std::string_view sign_of(BinaryOp op) {
        switch (op) {
            case BinaryOp::left_logical_shift:
            case BinaryOp::left_arithmetic_shift:
                return "<<";
            case BinaryOp::right_logical_shift:
            case BinaryOp::right_arithmetic_shift:
                return ">>";
            default:
                return to_string(op, 1);
        }
    }

    // 2 つの型を混ぜた C の型。
    inline CType joined(const Val& l, const Val& r) {
        const auto t = std::max(l.type, r.type);
        return t == CType::i64 && std::ranges::count(std::array{l.type, r.type}, CType::uns_long) ? CType::u64 : t;
    }

    // l op r。断る時は why に理由。
    inline std::optional<Val> arithmetic(BinaryOp op, Val l, Val r, const char*& why) {
        l = as_int(l);
        r = as_int(r);
        if (l.modular || r.modular) {
            why = "signed arithmetic whose value may not fit in its type";
            return std::nullopt;
        }
        // 計算しなくてよい物は書かない
        auto is = [](const Val& v, Wide n) { return v.lo == n && v.hi == n && !v.traps; };
        if ((op == BinaryOp::add || op == BinaryOp::sub) && is(r, 0)) {
            return l;
        }
        if ((op == BinaryOp::add && is(l, 0)) || (op == BinaryOp::mul && is(l, 1))) {
            return r;
        }
        if ((op == BinaryOp::mul || op == BinaryOp::div) && is(r, 1)) {
            return l;
        }
        if (op == BinaryOp::mul && is(l, l.lo) && is(r, r.lo) && fits_int(l.lo, l.lo) && fits_int(r.lo, r.lo) && fits_int(l.lo * r.lo, l.lo * r.lo)) {
            return number(l.lo * r.lo);
        }
        Wide lo = 0, hi = 0;
        bool over = false;
        auto corners = [&](auto&& f) {
            bool first = true;
            for (auto x : {l.lo, l.hi}) {
                for (auto y : {r.lo, r.hi}) {
                    Wide z = 0;
                    over = f(x, y, &z) || over;
                    lo = first ? z : std::min(lo, z);
                    hi = first ? z : std::max(hi, z);
                    first = false;
                }
            }
        };
        const bool left = op == BinaryOp::left_logical_shift || op == BinaryOp::left_arithmetic_shift;
        const bool right = op == BinaryOp::right_logical_shift || op == BinaryOp::right_arithmetic_shift;
        const bool negative = l.lo < 0 || r.lo < 0;
        const bool signs = (l.type == CType::int_ || l.type == CType::i64) && (r.type == CType::int_ || r.type == CType::i64);
        auto out = [&](const Val& x, const Val& y, CType type) {
            Val v{std::format("{} {} {}", place(x, prec_atom), sign_of(op), place(y, prec_atom)), Val::K::int_, prec_arith, lo, hi, type};
            v.traps = x.traps || y.traps;
            return v;
        };
        if (left || right) {
            if (r.lo < 0 || r.hi > 63) {
                why = "a shift by a value that may be negative or more than 63";
                return std::nullopt;
            }
            if (left && l.lo < 0) {
                why = "a left shift of a value that may be negative";
                return std::nullopt;
            }
        }
        switch (op) {
            case BinaryOp::add:
                corners([](Wide x, Wide y, Wide* z) { return __builtin_add_overflow(x, y, z); });
                break;
            case BinaryOp::sub:
                corners([](Wide x, Wide y, Wide* z) { return __builtin_sub_overflow(x, y, z); });
                break;
            case BinaryOp::mul:
                corners([](Wide x, Wide y, Wide* z) { return __builtin_mul_overflow(x, y, z); });
                break;
            case BinaryOp::left_logical_shift:
            case BinaryOp::left_arithmetic_shift: {
                corners([](Wide x, Wide y, Wide* z) { return __builtin_mul_overflow(x, power(std::size_t(y)), z); });
                const bool plain = l.type == CType::int_ && !over && fits_int(lo, hi) && r.hi < 31;
                const bool unsigned_32 = (l.type == CType::u32 || l.type == CType::uns_long) && !over && hi < power(32) && r.hi < 32;
                auto v = plain || unsigned_32 ? out(l, r, l.type) : out(as_u64(l), r, CType::u64);
                v.modular = over || hi >= power(64);
                return v;
            }
            case BinaryOp::right_logical_shift:
            case BinaryOp::right_arithmetic_shift: {
                lo = l.lo >= 0 ? l.lo >> int(r.hi) : l.lo >> int(r.lo);
                hi = l.hi >= 0 ? l.hi >> int(r.lo) : l.hi >> int(r.hi);
                const bool wide = l.type == CType::i64 || l.type == CType::u64;
                if (!wide && r.hi > 31) {
                    if (l.lo < 0) {
                        why = "a shift of a negative value by more than 31";
                        return std::nullopt;
                    }
                    l = as_u64(l);
                }
                return out(l, r, l.type);
            }
            case BinaryOp::bit_and:
            case BinaryOp::bit_or:
            case BinaryOp::bit_xor: {
                if (negative) {
                    if (!signs) {
                        why = "a bit operation between a value that may be negative and an unsigned one";
                        return std::nullopt;
                    }
                    std::size_t n = 0;
                    while (n < 63 && (std::min(l.lo, r.lo) < -power(n) || std::max(l.hi, r.hi) >= power(n))) {
                        n++;
                    }
                    lo = op == BinaryOp::bit_and && (l.lo >= 0 || r.lo >= 0) ? 0 : -power(n);
                    hi = power(n) - 1;
                }
                else if (op == BinaryOp::bit_and) {
                    hi = std::min(l.hi, r.hi);
                }
                else {
                    hi = 1;
                    while (hi <= std::max(l.hi, r.hi)) {
                        hi <<= 1;
                    }
                    hi--;
                }
                return out(l, r, joined(l, r));
            }
            case BinaryOp::div:
            case BinaryOp::mod: {
                // 0 で割る所は、読む前に検査してある (ReadChecks)
                if (negative && !signs) {
                    why = "a division between a value that may be negative and an unsigned one";
                    return std::nullopt;
                }
                const auto bound = std::max(l.hi, -l.lo);
                const auto most = op == BinaryOp::div ? bound : std::min(bound, std::max(r.hi, -r.lo));
                lo = negative ? -most : 0;
                hi = most;
                auto v = out(l, r, joined(l, r));
                v.traps = v.traps || r.lo <= 0;
                return v;
            }
            default:
                why = "an operator that a .wspec does not have";
                return std::nullopt;
        }
        // + - *
        if (!over && l.type == CType::int_ && r.type == CType::int_ && fits_int(lo, hi)) {
            return out(l, r, CType::int_);
        }
        const bool has_i64 = l.type == CType::i64 || r.type == CType::i64;
        const bool small = (l.type < CType::uns_long || l.type == CType::i64) && (r.type < CType::uns_long || r.type == CType::i64);
        if (!over && has_i64 && small && lo >= -power(63) && hi < power(63)) {
            return out(l, r, CType::i64);
        }
        if (!over && !negative && lo >= 0 && hi < power(32) && (l.type != CType::int_ || r.type != CType::int_)) {
            return out(l, r, joined(l, r));
        }
        if (l.type != CType::u64 && r.type != CType::u64) {
            auto& x = l.lo < 0 || (l.lo == l.hi && r.lo >= 0) ? r : l;
            x = as_u64(x);
        }
        auto v = out(l, r, CType::u64);
        v.modular = over || lo < 0 || hi >= power(64);
        return v;
    }

    inline std::optional<Val> compare(BinaryOp op, Val l, Val r, const char*& why) {
        l = as_int(l);
        r = as_int(r);
        if (l.modular || r.modular) {
            why = "signed arithmetic whose value may not fit in its type";
            return std::nullopt;
        }
        auto plain = [&](const Val& x, const Val& y) {
            auto v = Val::truth(std::format("{} {} {}", place(x, prec_arith), to_string(op, 1), place(y, prec_arith)), prec_compare);
            v.traps = x.traps || y.traps;
            return v;
        };
        // 範囲だけで決まる物
        auto known = [&](bool b) { return Val::truth(b ? "true" : "false", prec_atom); };
        const bool apart = l.hi < r.lo || r.hi < l.lo;
        if (l.lo == l.hi && r.lo == r.hi && l.lo == r.lo) {
            return known(op == BinaryOp::equal || op == BinaryOp::less_or_eq || op == BinaryOp::grater_or_eq);
        }
        if (apart && !l.traps && !r.traps) {
            const bool less = l.hi < r.lo;
            switch (op) {
                case BinaryOp::equal:
                    return known(false);
                case BinaryOp::not_equal:
                    return known(true);
                case BinaryOp::less:
                case BinaryOp::less_or_eq:
                    return known(less);
                default:
                    return known(!less);
            }
        }
        if (!l.traps && !r.traps) {
            const bool same = l.text == r.text;
            if ((op == BinaryOp::grater_or_eq && (same || l.lo >= r.hi)) || (op == BinaryOp::less_or_eq && (same || l.hi <= r.lo)) || (op == BinaryOp::equal && same)) {
                return known(true);
            }
            if ((op == BinaryOp::less && (same || l.lo >= r.hi)) || (op == BinaryOp::grater && (same || l.hi <= r.lo)) || (op == BinaryOp::not_equal && same)) {
                return known(false);
            }
        }
        auto is_signed = [](const Val& v) { return v.type == CType::int_ || v.type == CType::i64; };
        if ((l.lo >= 0 && r.lo >= 0) || (is_signed(l) && is_signed(r))) {
            return plain(l, r);
        }
        if ((l.type == CType::i64 && r.type == CType::u32) || (l.type == CType::u32 && r.type == CType::i64)) {
            return plain(l, r);
        }
        // 片方だけが負になりうる。C は負の値を大きい数にしてしまうので、先に符号を見る
        const bool left_negative = l.lo < 0;
        auto& n = left_negative ? l : r;
        if (!is_signed(n) || (left_negative ? r.lo : l.lo) < 0) {
            why = "a comparison between a value that may be negative and an unsigned one";
            return std::nullopt;
        }
        const bool when_negative = op == BinaryOp::not_equal || (left_negative ? op == BinaryOp::less || op == BinaryOp::less_or_eq : op == BinaryOp::grater || op == BinaryOp::grater_or_eq);
        auto sign = Val::truth(place(n, prec_arith) + (when_negative ? " < 0" : " >= 0"), prec_compare);
        auto v = when_negative ? either(sign, plain(l, r)) : both(sign, plain(l, r));
        v.traps = l.traps || r.traps;
        return v;
    }

    // cond ? x : y。式に条件が無いので、真偽値は and / or で、整数は 0 か 1 の条件との掛け算で書く。
    inline std::optional<Val> choose(const Val& cond, Val x, Val y, const char*& why) {
        // 値の無い側は必ず失敗する腕で、その検査は別に書いてある
        if (y.k == Val::K::none || (cond.text == "true" && x.k != Val::K::none)) {
            return x;
        }
        if (x.k == Val::K::none || cond.text == "false") {
            return y;
        }
        if (x.k == Val::K::bool_ && y.k == Val::K::bool_) {
            return either(both(cond, x), both(not_(cond), y));
        }
        x = as_int(x);
        y = as_int(y);
        if (x.k != Val::K::int_ || y.k != Val::K::int_) {
            why = "a choice between values that are not numbers";
            return std::nullopt;
        }
        if (x.text == y.text) {
            return x;
        }
        if (x.modular || y.modular || ((x.lo < 0 || y.lo < 0) && (x.type != CType::int_ || y.type != CType::int_))) {
            why = "a choice between numbers of which one may be negative";
            return std::nullopt;
        }
        if (x.traps || y.traps) {
            why = "a choice whose sides divide: a .wspec computes both sides";
            return std::nullopt;
        }
        auto times = [](const Val& c, const Val& v) { return place(c, prec_atom) + " * " + place(v, prec_atom); };
        Val v;
        const bool no_x = x.text == "0", no_y = y.text == "0";
        v.text = no_y ? times(cond, x) : no_x ? times(not_(cond), y) : std::format("({}) + ({})", times(cond, x), times(not_(cond), y));
        v.prec = prec_arith;
        v.lo = std::min(x.lo, y.lo);
        v.hi = std::max(x.hi, y.hi);
        v.type = joined(x, y);
        return v;
    }
}  // namespace brgen::nast::backend::wirespec
