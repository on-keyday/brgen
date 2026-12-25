/*license*/
#pragma once
#include "../node/nodes.h"

#include <core/common/error.h>
#include <vector>

// 値を捨てている式だけの文に warning を出す。型が揃った後に回す。
//
// 検査になる文は、一番外側が比較、`&&`、`||` の式だけ。parser がそれを Assert にするので、
// 式のまま残った文は値を捨てている。決まりも文言も src/core/middle/replace_assert.h と同じ。
//
// 対象にしない物:
//   test の本体                    bool の式はどれも検査
//   値になる if / match の最後の式  その値を使う所がある
//   bool を返さない呼び出し         副作用のために呼ぶ
//   `..`                           空の文
namespace brgen::nast::bind {

    struct UnusedCheck {
        Arena& a;
        LocationError& err;
        std::size_t warnings = 0;

        void run(const std::vector<Node<Module>>& modules);

       private:
        void check(Node<Expr> e);
    };

}  // namespace brgen::nast::bind
