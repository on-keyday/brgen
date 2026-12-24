/*license*/
#pragma once
#include "../node/nodes.h"

#include <core/common/error.h>
#include <vector>

// どの出力でも意味を持たない書き方の検査。型と定数の値が揃った後に回す。
//
//   符号なしの値と負の値の比較    値の比較、match の分岐、field の期待値のどれでも。
//                                 bit の並びとして比べるなら `u8(-2)` と書く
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
        void check_function(Node<Function> fn);
    };

}  // namespace brgen::nast::bind
