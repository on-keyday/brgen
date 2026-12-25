/*license*/
#pragma once
#include "../node/nodes.h"

#include <core/common/error.h>
#include <set>
#include <vector>

// 言語内テスト (`test "名前":`) と、失敗しうる値 (FallibleType) の置き場所の検査。
// 型と Requirements が揃った後に回す。決まりは docs/in_language_testing.md。
//
//   test の名前は module の中で 1 つだけ
//   test の本体は `:=` / `::=` の定義と、bool の検査だけ (上から順に実行する)
//   K.decode(bytes) は test の中だけ。引数はバイト列 1 つで、state の要る K は不可
//   失敗しうる値を置けるのは `:=` の local だけ。使えるのは is_error、メンバアクセス、比較
//   is_error の引数は失敗しうる値だけ
namespace brgen::nast::bind {

    struct TestCheck {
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
        void check_body(Node<Test> test);
        void check_decode(Node<Call> call);
        // 失敗しうる値を置いてよい場所の式 (括弧を剥がしたもの) を allowed に集める。
        void collect_places(Node<Module> mod, std::set<std::uint32_t>& allowed);
    };

}  // namespace brgen::nast::bind
