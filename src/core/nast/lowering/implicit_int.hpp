/*license*/
#pragma once
#include "lowering.hpp"

#include <string>
#include <vector>

// format 型の値を整数として読む所。配列と subrange の長さ、subrange の位置 (暗黙の変換) と、整数か enum への明示の
// 変換を拾う:
//
//   length :VarInt / data :[length]u8   ->  [length.u64()]u8
//   u8(flags) / Kind(num)               ->  u8(flags.u64()) / Kind(num.u8())
//
// 整数との比較 (`length == 0`) は拾わない。元の front end (src/core/middle の
// typing) が型の誤りとして拒否する形で、nast の拡張にはしない。
// 変換に使うのはその format の cast method。元の parse.cpp の is_cast と同じく、
// 引数が無く、名前が整数型の名前で、戻り値がその名前と同じ符号と幅の整数型の
// fn (`fn u64() -> u64`)。選び方は ebmgen の add_cast_func.cpp に合わせる:
//
//   欲しい型と戻り値の型が同じ候補があればそれ
//   無ければ整数を返す候補。1 つならそれ、2 つ以上なら選ばない
//   (ebmgen は最後の候補を取る。ここでは決まらないものとして断る)
//
// 結果は LoweredImplicitInt 表 (由来の式がキー) に置く。元の木は書き換えない。
// 綴る側は、式を綴る / 型を引くときに表を引いて、あれば変換した式を使う。
// 拾えなかった式は表に無いので、綴る側は今までどおり断る。

namespace brgen::nast::lowering {

    // t が指す format。分岐の中で宣言した field の型 (UnionType) なら、それを持つ分岐の
    // 全部で同じ format の時だけ。format でなければ null。
    Node<Format> format_of_type(Context& c, Node<Type> t);

    // fmt の cast method (元の is_cast に当たるもの)。宣言の順。
    std::vector<Node<Function>> cast_methods(Context& c, Node<Format> fmt);

    // e (format 型) を整数として読む呼び出し `e.u64()`。want は欲しい整数型
    // (無ければ null)。表に置いて返す。選べなければ null で、why に理由を入れる。
    Node<Expr> lower_implicit_int(Context& c, Node<Expr> e, Node<Type> want, std::string* why = nullptr);

    // root の下の配列と subrange の長さ、subrange の位置、明示の変換を拾って表に置く。
    void pick_implicit_ints(Context& c, NodeAny root);

}  // namespace brgen::nast::lowering
