/*license*/
#pragma once
#include "lowering.hpp"
#include "field_io.hpp"

#include <string>

// 入力全体の先頭から数えた位置にある field (`input = input.subrange(n, offset)`)。
// 先頭は、利用者が呼んだ decode が始まった位置で、input.offset の 0 と同じ。入れ子の
// 部分範囲の中でも、入力全体から数える。読んでも外側の位置は動かない。
// ただし `input = data` の中では、data が入力全体である (rebrgen の ADR 0088)。
//
// 読む側は、入口で作った「入力全体の at から n バイトを返す物」を入れ子の decode へ渡す。
// 渡すのは reads_at_offset が真の format だけで、他の format の形は変わらない。
// 書く側は、どこに書くかを値から決められないので、その field に来たら必ず失敗する。

namespace brgen::nast::lowering {

    // fmt の decode が、自分か入れ子の format で、自分が読んでいる入力の offset の付いた field を読むか。
    // `input = data` の中で読む物は data の offset なので、数えない。
    bool reads_at_offset(Context& c, Node<Format> fmt);

    // from の decode が to の decode に届くか (from == to なら真)。offset の付いた field を
    // 通って自分に戻る形式は、入力を消費しないので、終わらない再帰になりうる。
    bool decode_reaches(Context& c, Node<Format> from, Node<Format> to);

    // encode が必ず失敗する field の知らせ。無ければ空。
    std::string offset_field_note(Context& c, Node<Format> fmt);

}  // namespace brgen::nast::lowering
