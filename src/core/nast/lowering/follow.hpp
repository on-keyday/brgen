/*license*/
#pragma once
#include "lowering.hpp"
#include "field_io.hpp"

#include <optional>
#include <string>
#include <vector>

// field の後ろに何が来るか。長さの書かれていない配列 (`[..]u8`) をどこまで
// 読むかはこれで決まる:
//
//   end       後ろに何も無い             入力の終わりまで
//   fixed     後ろは幅の決まった field    eventual が end なら、残りから後ろの
//                                         固定幅 (tail_bits) を除いたところまで
//   constant  すぐ後ろが文字列の期待値    その値 (終端) が現れるところまで
//   normal    後ろは幅の決まらないもの    決められない
//
// 後ろに `[n]T` があっても、n が配列を読む前に決まっている値 (前の field、state、定数) だけで
// 書かれていれば fixed / end として数え、個数の式を tail_lengths に置く。読む前にその和を求める。
// n が後ろの field を使う物、間に代入や fn の呼び出しがある物は normal のまま。
//
// 固定幅の field より後ろにある文字列の期待値は、終端でなく幅の決まった field として
// 数える (`data :[..]u8`、`fcs :u16`、`end :"\x7e"`)。値が合うかは、その field が読んだ時に調べる。
//
// 元実装の middle (type_attribute.cpp の Follow / eventual_follow /
// fixed_tail_size) と、この文字列の扱いのほかは同じ規則。ebmgen の convert/decode.cpp はこれを見て
// 配列の読み方を変えている。違いは単位で、元実装は struct ごと (分岐の腕は
// 別の struct)、ここは Body ごと。分岐 (If / Match) は、どの腕を通っても同じ幅なら
// (検査だけの腕は 0) 幅の決まった field と同じに数え、そうでなければ幅の決まらないもの
// として数える。検査だけの分岐を挟んだ文字列の期待値は断る (終端かどうかを決めていない)。
//
// 解析の段の表にせず、呼ばれたときに Body を見て答える。答えは
// Body の並びと TypeSize だけから決まる。

namespace brgen::nast::lowering {

    struct FieldFollow {
        enum class Kind : std::uint8_t {
            end,
            fixed,
            constant,
            normal,
        };
        Kind kind = Kind::end;
        // 後ろで最初に来る固定幅でないもの (end / constant / normal)。constant は kind も constant の時だけ。
        Kind eventual = Kind::end;
        // eventual が end のとき、後ろの固定幅の field の合計ビット数。
        std::optional<std::uint64_t> tail_bits;
        // 後ろの、個数が実行時に決まる配列。長さは tail_bits に入っていない。
        struct TailLength {
            Node<Expr> count;
            std::uint64_t element_bytes = 0;
        };
        std::vector<TailLength> tail_lengths;
        // すぐ後ろの field (constant ならその終端)。end なら null。
        Node<Field> next;
    };

    // decode が T を 1 つ読んで進む長さの下限 (ビット)。長さの無い配列の要素が 0 だと、読んでも
    // 入力が減らず、配列が終わらない。
    //   none  必ず 0。そういう配列は生成の時に断る
    //   some  必ず 1 ビット以上
    //   maybe 入力による。1 要素ごとに進んだことを確かめる
    enum class Progress : std::uint8_t {
        none,
        some,
        maybe,
    };
    Progress element_progress(Context& c, Node<Type> t);

    // body の statements[index] にある field について。
    FieldFollow field_follow(Context& c, Node<Body> body, std::size_t index);

    // `content :[..]u8`、固定幅の field、`zeros :[..]T(v)` の順に並んで終わる形 (ADR 0055)。
    // decode は入力の末尾から v に合う要素が続く限り zeros に入れ、その前を固定幅の field、
    // 残りを content にする。
    struct TrailingRepeat {
        Node<Field> run;                // zeros
        Node<Type> element;             // T
        ScalarShape shape;              // T の読み方 (整数か enum。順は静的に決まっている)
        Node<Expr> expected;            // v
        Node<Field> previous;           // zeros のすぐ前の field (間に何も無ければ content)
        std::uint64_t fixed_bytes = 0;  // content と zeros の間の長さ
    };

    // body の statements[index] にある長さの無い配列 (content) について。この形でなければ空。
    // この形だが区切りが決まらないなら空で、理由を why に置く。
    std::optional<TrailingRepeat> trailing_repeat(Context& c, Node<Body> body, std::size_t index, const char** why);

    // statements[index] が zeros なら、その形 (index は content でなく zeros の方)。
    std::optional<TrailingRepeat> trailing_repeat_of_run(Context& c, Node<Body> body, std::size_t index, const char** why);

    // encode の検査: zeros のすぐ前に書く値が v で終わらない。終わると、読んだ時に区切りが
    // 変わる。前の field から作れなければ null で、理由を why に置く。
    Node<Expr> trailing_border(Context& c, const TrailingRepeat& r, const char** why);

    // 文字列の期待値の型 (`magic :"ustar\0"`) が表すバイト列。
    std::optional<std::string> literal_bytes(Context& c, Node<Type> t);

}  // namespace brgen::nast::lowering
