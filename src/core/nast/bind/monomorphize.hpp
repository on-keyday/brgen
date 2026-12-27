/*license*/
#pragma once
#include "../node/nodes.h"
#include "scope_resolver.hpp"

#include <core/common/error.h>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

// generic format の実体化。`f :Foo[u8]` ごとに `Foo_u8` という普通の Format を作り、
// GenericType をそれへの IdentType に差し替える。後ろの段とバックエンドは generic を
// 知らなくてよい (ADR 0002 と同じ考え方。対になる段は src/core/middle/monomorphize.cpp で、
// 名前の付け方は必ず揃える)。
//
// **名前解決の後、レシーバの実体化の前に置く。** 前だと `lib.Foo[P]` の P がどの file の
// P か分からない。後だと、型引数で変わる型・定数・幅の表を作り直すことになる。
//
//   - 複製は所有木だけ。型パラメータを指す IdentType は型引数に、式の中の T は
//     TypeLiteral に置き換わる。複製した本体には Binder と ScopeResolver をかけ直す。
//   - 型引数は**使う側**のスコープの名前なので、解決済みの結果ごと複製し、かけ直しの
//     ときには降りない (ScopeResolver::skip)。
//   - 複製は**元の宣言のすぐ後ろ**に置く。`input.endian` は書かれた位置で効くので、
//     末尾に足すと後ろの指定まで効いてしまう。
//   - 複製の中に新しく現れた GenericType も実体化する。同じ型引数の組は 1 つにまとめる。
//
// 元の GenericFormat は残す (バックエンドは見ない)。

namespace brgen::nast::bind {

    struct Monomorphize {
        Arena& a;
        SideTables& tables;
        LocationError& err;
        ScopeResolver& resolver;

        std::size_t instantiated = 0;
        std::size_t errors = 0;

        void run(const std::vector<Node<Module>>& modules);

        // 以下は実装の内側。
        struct Instance {
            Node<GenericFormat> base;
            std::vector<Node<Type>> arguments;
            Node<Format> format;
        };
        std::vector<Instance> instances_;
        std::unordered_set<std::string> taken_;

        void collect_names(const std::vector<Node<Module>>& modules);
        std::string unique_name(const std::string& name);
        // `T` / `lib.T` が指す宣言。
        Node<Statement> target_of(Node<Type> t);
        std::optional<std::uint64_t> constant_length(Node<ArrayType> t);
        bool uses_field(Node<Expr> length);
        std::string type_name(Node<Type> t);
        std::string mangled(Node<GenericFormat> base, const std::vector<Node<Type>>& args);
        bool same_type(Node<Type> l, Node<Type> r);
        std::size_t count_types(Node<Type> t, std::size_t limit);
        // 断るときは診断を積んで null。
        Node<Format> instance_of(Node<GenericType> t, std::vector<Instance>& created);
        void place(const std::vector<Node<Module>>& modules, const Instance& made);
    };

}  // namespace brgen::nast::bind
