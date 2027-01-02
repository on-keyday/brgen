/*license*/
#pragma once
#include "lowering.hpp"

#include <expected>
#include <string>
#include <vector>

// `next :u8(input.peek = true)`: 読むが、位置は進めない field (ADR 0088。ebmgen の
// convert/peek.cpp と同じ規則)。
//
// encode は next の byte を書かず、次に書く field の値が next と同じ事を確かめる。違うまま
// 書くと、読んだ時に別の物になる。次の field は生成の時に決める:
//
//   - 同じ文の並びの後ろの最初の field。間に置けるのは検査と宣言、if、match だけ
//   - if の腕の最初の field も次の field で、if の後の field は、その腕を通らなかった時だけ次になる
//   - format なら、その最初の field
//   - 幅、符号、byte の順が next と同じ整数 (enum を含む)
//
// どれかに当たらない時は生成時の error。

namespace brgen::nast::lowering {

    struct PeekError {
        NodeAny where;
        std::string message;
    };

    // input.peek = true の field か。`= false` と `= 0` は普通の field。
    std::expected<bool, PeekError> is_peek(Context& c, Node<Field> f);
    // input.peek の引数が付いているか (値は見ない)。
    bool has_peek_argument(Context& c, Node<Field> f);

    // next の前に置く検査。holds は `next == 次の値`、または `先に別の field を書いた || next == 次の値`。
    struct PeekCheck {
        Node<Field> peek;
        Node<Field> next;
        Node<Expr> holds;
    };

    // body に直に並ぶ peek の field の検査。next は body の中か、その分岐の腕の中の field。
    std::expected<std::vector<PeekCheck>, PeekError> peek_checks(Context& c, Node<Body> body);

}  // namespace brgen::nast::lowering
