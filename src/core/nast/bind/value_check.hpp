/*license*/
#pragma once
#include "../node/nodes.h"

#include <core/common/error.h>
#include <string>
#include <vector>

// どの出力でも意味を持たない書き方の検査。型と定数の値が揃った後に回す。
//
//   符号なしの値と負の値の比較    値の比較、match の分岐、field の期待値のどれでも。
//                                 bit の並びとして比べるなら `u8(-2)` と書く。両方の値が
//                                 分かっている比較は、値どうしで比べるので対象にしない
//   from_bits / to_bits の引数    from_bits は同じ幅の符号なし整数か、その幅に収まる定数だけ
//   符号なしへの負の定数の代入    `a = -2` と、fn の引数 `f(-2)`、戻り値 `return -2`
//   戻り値の型の無い fn の `return 値`
namespace brgen::nast::bind {

    struct ValueCheck {
        Arena& a;
        SideTables& tables;
        LocationError& err;
        std::size_t errors = 0;

        void run(const std::vector<Node<Module>>& modules);

       private:
        void report(NodeAny n, auto&&... msg) {
            (void)err.error(a.header_at(n.id())->loc, msg...);
            errors++;
        }
        // type の値を expected (範囲や複数の値も) と比べる所。
        void check_compare(Node<Type> type, Node<Expr> expected);
        // type の変数や引数に value を入れる所。what は入れる先 (`argument x of fn f`)。
        void check_store(Node<Type> type, Node<Expr> value, const std::string& what);
        void check_call(Node<Call> call);
        void check_function(Node<Function> fn);
        // f32.from_bits(x) / x.to_bits() の引数 (ADR 0058)。
        void check_bit_cast(Node<BitCast> cast);
    };

}  // namespace brgen::nast::bind
