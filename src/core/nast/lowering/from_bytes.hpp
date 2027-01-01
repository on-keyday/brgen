/*license*/
#pragma once
#include "lowering.hpp"

#include <expected>
#include <optional>
#include <string>
#include <vector>

// `x :T(input = data)` (rebrgen の ADR 0070): x を、前の field data の byte 列から読む。
//
//   decode  data の byte 列を新しい入力として、先頭から x を読む。余れば失敗。今の入力の位置は動かない。
//   encode  data と、data の長さを持つ field (n) を x から作り直す。先に書く方 (at) の直前で作り、
//           x の位置では何も書かない。大きさを数えるだけの時は object を変えず、n と data.length を
//           x の大きさに読み替える。
//
// x の中の input.offset と input.align は、data の先頭を 0 として数える。
//
// 意味は ebmgen (convert/statement.cpp の plan_from_bytes) と同じ。書けない形は error で、次は ebmgen が
// 通しても断る (encode で x を前に出して書くと、意味が変わるか、決まっていない):
//   x が state 変数を使う、x の型や引数に input.offset を直に書く (どちらの入力の位置かが未決)、x の中で offset の付いた部分範囲を読む (どの入力の先頭から数えるかが未決)、x が間で定義した変数を使う、間で return する、
//   format の fn が n か data を使う (大きさを数える時は値が無い)。

namespace brgen::nast::lowering {

    struct FromBytes {
        Node<Field> field;                   // x
        Node<Field> data;
        Node<Field> length;                  // n。data の長さが整数の field そのものの時だけ
        Node<Expr> length_expr;              // encode が変えない長さの式。`[..]` と n と定数なら null
        std::optional<std::uint64_t> fixed;  // 定数の長さ
        std::size_t index = 0;               // 並びの中の x の位置
        std::size_t at = 0;                  // この文の前で作り直す
    };
    struct FromBytesError {
        NodeAny where;
        std::string message;
    };

    // fmt の中の body に直に在る物。並びの順。
    std::expected<std::vector<FromBytes>, FromBytesError> from_bytes(Context& c, Node<Format> fmt, Node<Body> body);

    // e が名前で指す、自分の format の field。
    Node<Field> own_field(Context& c, Node<Expr> e);

}  // namespace brgen::nast::lowering
