/*license*/
#pragma once
#include "lowering.hpp"

// 実行時に決まるバイト順を、代入の位置で 1 つの変数に落とす。
//
//   input.endian = order.is_big ? config.endian.big : config.endian.little
//     ->  endian<id> = <その式>          代入の位置に置く (呼ぶ側が置く)
//         ... is_little_endian(..) が endian<id> を読む
//
// 式は代入の位置で 1 度だけ評価されるものなので、field ごとに展開しては
// いけない (参照している field が先に進んでいれば別の答えになるし、同じ式を
// field の数だけ焼くことになる)。EBM が ENDIAN_VARIABLE という文に落として
// いるのと同じ理由。
//
// endian<id> は由来のノード番号から作る鍵 (derived_name)。生成物の名前は backend/names.hpp。
// 「誰が名付けたか」を引く仕組みは要らない — 由来が決まれば名前も決まる。
//
// 宣言は組まない。型と初期値は分かっているが、宣言の書き方は言語ごとに違う
// (conditional と同じ線引き)。名前と値を返すので、置くのは呼ぶ側。

namespace brgen::nast::lowering {

    // 由来の SpecifyOrder をキーに表へ置く。2 度呼んでも同じものを返す。
    // `input.endian` 以外の指定 (bit_order 系) には作らない。
    LoweredEndianVariable* lower_endian_variable(Context& c, Node<SpecifyOrder> order);

    // 順の値を「little か」の bool の式にする。endian<id> を bool で持つ言語が使う。
    //
    //   config.endian.little / .big   true / false
    //   config.endian.native          IsLittleEndian (order なし)
    //   c ? x : y                     両方を直して畳む (`c ? little : big` は c)
    //   bool の式                     そのまま。`input.endian = order.is_little` の true は little
    //
    // それ以外は null。
    Node<Expr> is_little_value(Context& c, Node<Expr> value);

}  // namespace brgen::nast::lowering
