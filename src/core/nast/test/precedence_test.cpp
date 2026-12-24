/*license*/
// backend/precedence.hpp の判定。ヘッダだけを使う。
//
// 言語の表は 2 つ: .bgn の層をそのまま使う表 (Go はこれと同じ並び) と、JS の表
// (& ^ | が比較より弱く、+ が << や & より強い)。JS の表は nast2ts が持つものの
// 見本で、ここでは「.bgn と結び方が違う組を包むこと」を確かめるために置く。
#include "backend/precedence.hpp"

#include <format>
#include <iostream>

using namespace brgen::nast;
using namespace brgen::nast::backend::precedence;

namespace {

    // .bgn の parser と同じ強さ。
    struct BgnPrec {
        static int binary(BinaryOp op) {
            auto p = bgn_binary(op);
            // 中置で綴るのは比較・論理より強い層まで (三項・範囲・代入・カンマは綴らない)
            return p >= bgn_binary(BinaryOp::logical_or) ? p : 0;
        }
        static Assoc assoc(BinaryOp op) {
            return bgn_binary(op) == bgn_binary(BinaryOp::equal) ? Assoc::none : Assoc::left;
        }
        static bool associative(BinaryOp op) {
            return op == BinaryOp::logical_and || op == BinaryOp::logical_or;
        }
        static bool mix_needs_paren(BinaryOp, BinaryOp) {
            return false;
        }
        static constexpr int unary = 100;
        static constexpr int postfix = 101;
    };
    static_assert(Table<BgnPrec>);

    // JS (MDN の Operator precedence。大きいほど強い)。
    struct JsPrec {
        static int binary(BinaryOp op) {
            switch (op) {
                case BinaryOp::mul:
                case BinaryOp::div:
                case BinaryOp::mod:
                    return 12;
                case BinaryOp::add:
                case BinaryOp::sub:
                    return 11;
                case BinaryOp::left_logical_shift:
                case BinaryOp::right_logical_shift:
                case BinaryOp::left_arithmetic_shift:
                case BinaryOp::right_arithmetic_shift:
                    return 10;
                case BinaryOp::less:
                case BinaryOp::less_or_eq:
                case BinaryOp::grater:
                case BinaryOp::grater_or_eq:
                    return 9;
                case BinaryOp::equal:
                case BinaryOp::not_equal:
                    return 8;
                case BinaryOp::bit_and:
                    return 7;
                case BinaryOp::bit_xor:
                    return 6;
                case BinaryOp::bit_or:
                    return 5;
                case BinaryOp::logical_and:
                    return 4;
                case BinaryOp::logical_or:
                    return 3;
                default:
                    return 0;
            }
        }
        static Assoc assoc(BinaryOp) {
            return Assoc::left;
        }
        static bool associative(BinaryOp op) {
            return op == BinaryOp::logical_and || op == BinaryOp::logical_or;
        }
        static bool mix_needs_paren(BinaryOp, BinaryOp) {
            return false;
        }
        static constexpr int unary = 14;
        static constexpr int postfix = 17;
    };
    static_assert(Table<JsPrec>);

    // mix_needs_paren を使う表 (JS の `??` と `||` のような組を、ここでは && と || で真似る)。
    struct MixPrec : BgnPrec {
        static bool mix_needs_paren(BinaryOp parent, BinaryOp child) {
            return parent == BinaryOp::logical_or && child == BinaryOp::logical_and;
        }
    };
    static_assert(Table<MixPrec>);

    int failures = 0;

    void check(bool got, bool want, std::string_view what) {
        std::cout << (got == want ? "  [ok] " : "  [NG] ") << what << "\n";
        failures += got != want;
    }

    template <class L>
    bool wraps(BinaryOp parent, Side side, BinaryOp child) {
        return wrap<L>(operand_need<L>(parent, side), child);
    }

}  // namespace

int main() {
    using enum BinaryOp;
    using enum Side;
    std::cout << "bgn_binary\n";
    check(bgn_binary(mul) > bgn_binary(add), true, "* は + より強い");
    check(bgn_binary(bit_and) == bgn_binary(mul), true, "& は * と同じ層");
    check(bgn_binary(bit_or) == bgn_binary(add), true, "| は + と同じ層");
    check(bgn_binary(add) > bgn_binary(equal), true, "+ は == より強い");
    check(bgn_binary(equal) > bgn_binary(logical_and), true, "== は && より強い");
    check(bgn_binary(logical_and) > bgn_binary(logical_or), true, "&& は || より強い");

    std::cout << ".bgn の表 (木の通りに綴れば括弧は要らない)\n";
    check(wraps<BgnPrec>(equal, left, bit_and), false, "a & b == c");
    check(wraps<BgnPrec>(sub, left, sub), false, "(a - b) - c");
    check(wraps<BgnPrec>(sub, right, sub), true, "a - (b - c) は包む");
    check(wraps<BgnPrec>(logical_and, right, logical_and), false, "a && (b && c) は包まない (associative)");
    check(wraps<BgnPrec>(logical_and, right, logical_or), true, "a && (b || c) は包む");
    check(wraps<BgnPrec>(logical_and, left, logical_or), true, "(a || b) && c は包む");
    check(wrap<BgnPrec>(unary_operand<BgnPrec>(), logical_or), true, "!(a || b) は包む");
    check(wrap<BgnPrec>(postfix_base<BgnPrec>(), add), true, "(a + b).x は包む");
    check(wraps<BgnPrec>(equal, left, equal), true, "比較の連鎖 (assoc none) は包む");
    check(wraps<BgnPrec>(equal, right, equal), true, "比較の連鎖 (assoc none) は右も包む");
    check(wrap<BgnPrec>(Need{}, logical_or), false, "要求なしの場所は包まない");

    std::cout << "JS の表 (.bgn と結び方が違う組を包む)\n";
    check(wraps<JsPrec>(equal, left, bit_and), true, "(a & b) == c は & を包む");
    check(wraps<JsPrec>(equal, left, bit_xor), true, "(a ^ b) == c は ^ を包む");
    check(wraps<JsPrec>(equal, left, bit_or), true, "(a | b) == c は | を包む");
    check(wraps<JsPrec>(less, right, bit_and), true, "a < (b & c) は & を包む");
    check(wraps<JsPrec>(add, left, bit_and), true, "(a & b) + c は & を包む");
    check(wraps<JsPrec>(add, left, left_logical_shift), true, "(a << b) + c は << を包む");
    check(wraps<JsPrec>(bit_or, right, bit_and), false, "a | (b & c) は包まない");
    // .bgn では a | b ^ c は同じ層の左結合で (a | b) ^ c。JS では ^ が | より強いので包む
    check(wraps<JsPrec>(bit_xor, left, bit_or), true, "(a | b) ^ c は | を包む");

    std::cout << "mix_needs_paren\n";
    check(wraps<MixPrec>(logical_or, left, logical_and), true, "強さが足りても組で包む");
    check(wraps<MixPrec>(logical_and, left, logical_or), true, "強さで包む");
    check(wraps<MixPrec>(logical_or, left, logical_or), false, "組に無いものは包まない");

    std::cout << (failures ? "FAIL" : "PASS") << std::format(" ({} failures)\n", failures);
    return failures != 0;
}
