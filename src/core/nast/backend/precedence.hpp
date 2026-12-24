/*license*/
#pragma once
#include "../node/nodes.h"

#include <concepts>
#include <cstdint>
#include <optional>
#include <string_view>

// 二項演算子を綴るときに括弧が要るか。言語に依らない判定だけを持ち、言語ごとの
// 強さの表は各バックエンドが渡す。
//
// .bgn の木は結合の通りに括弧を持っている (parser は Paren を残し、node/build.h の
// Builder は合成した被演算子を包む)。それでも綴りで誤るのは 2 つの場合:
//
//   1. 言語の強さが .bgn と違う。JS では & ^ | が比較より弱いので、.bgn の
//      `a & 0x80 == 0` ((a & 0x80) == 0 と結ぶ) をそのまま綴ると誤る。Go は .bgn と
//      同じ層なのでこれは起きない
//   2. 元のノードの代わりに別の木を綴る (available() / 範囲との比較の lowering)。
//      差し替えた木の頂点 (|| など) が、元のノードが置かれていた場所より弱いことがある
//      (`flag == 0 && available(v)` が `... && k == 1 || k == 2` になった実例)
//
// 使い方: 綴る側は「今の位置が要求する強さ」(Need) を子へ渡し、二項を綴ったあと
// wrap(need, op) が真なら括弧で包む。差し替えた木を綴るときは、元のノードの Need を
// そのまま渡す。Paren・呼び出しの引数・添字の中・変換 `T(x)` の中は Need{} (要求なし)。

namespace brgen::nast::backend::precedence {

    enum class Assoc : std::uint8_t {
        left,   // a - b - c は (a - b) - c
        right,  // a ** b ** c は a ** (b ** c)
        none,   // 連鎖できない (どちらの側でも同じ強さなら包む)
    };

    enum class Side : std::uint8_t {
        left,
        right,
    };

    // 言語の表 L の契約:
    //
    //   static int binary(BinaryOp op)
    //       中置で綴るときの強さ。**大きいほど強く結ぶ** (Go なら * が 5、|| が 1)。
    //       0 は「中置で綴らない」: 呼ぶ側が関数呼び出しなどの原子として綴る
    //   static Assoc assoc(BinaryOp op)
    //       同じ強さが並んだときの結び方
    //   static bool associative(BinaryOp op)
    //       右に同じ演算子が来ても値が変わらない (&& / ||)。真なら右の被演算子に
    //       同じ強さを許し、既存の出力に要らない括弧を足さない。値が変わりうるもの
    //       (整数の + * は型変換を挟むと変わりうる) は偽にする
    //   static bool mix_needs_paren(BinaryOp parent, BinaryOp child)
    //       強さでは足りるのに、混ぜると構文エラーか読み違いになる組。真なら包む。
    //       .bgn の BinaryOp に無い演算子 (JS の `??` / `**`、Go の `&^`) をバックエンドが
    //       綴るときは、その式を原子として自分で包む — この表には載らない
    //   static constexpr int unary
    //       前置の単項 (- ! ^ ~) の強さ。どの binary より大きくする。JS の `-a ** b` の
    //       ように単項を左に置けない演算子は、その左の Need を unary + 1 にする
    //       (operand_need を使わずに自分で作る)
    //   static constexpr int postfix
    //       添字・選択子・呼び出しの base に要る強さ。unary より大きくする
    template <class L>
    concept Table = requires(BinaryOp op) {
        { L::binary(op) } -> std::convertible_to<int>;
        { L::assoc(op) } -> std::convertible_to<Assoc>;
        { L::associative(op) } -> std::convertible_to<bool>;
        { L::mix_needs_paren(op, op) } -> std::convertible_to<bool>;
        { L::unary } -> std::convertible_to<int>;
        { L::postfix } -> std::convertible_to<int>;
    };

    // 置き場所が要求するもの。prec より弱い二項は包む。parent はその場所を作った
    // 二項 (mix_needs_paren の判定用)。
    struct Need {
        int prec = 0;
        std::optional<BinaryOp> parent;
    };

    // parent の side 側の被演算子に要るもの。
    template <Table L>
    constexpr Need operand_need(BinaryOp parent, Side side) {
        int p = L::binary(parent);
        auto as = L::assoc(parent);
        bool same_ok = side == Side::left ? as == Assoc::left
                                          : as == Assoc::right || (as == Assoc::left && L::associative(parent));
        return Need{.prec = same_ok ? p : p + 1, .parent = parent};
    }

    template <Table L>
    constexpr Need unary_operand() {
        return Need{.prec = L::unary};
    }

    template <Table L>
    constexpr Need postfix_base() {
        return Need{.prec = L::postfix};
    }

    // need の場所に op の二項を綴るとき、括弧で包むか。
    template <Table L>
    constexpr bool wrap(const Need& need, BinaryOp op) {
        if (L::binary(op) < need.prec) {
            return true;
        }
        return need.parent && L::mix_needs_paren(*need.parent, op);
    }

    // .bgn の parser の強さ (nodes.json の BinaryOp.layers、parser の bin_layers)。
    // 層の並びが強い順なので、後ろの層ほど小さい値にする。比較の層は連鎖できない
    // (parser がエラーにする) ので assoc は none、それ以外の中置は左結合。
    // 言語の表を書くときに、.bgn と結び方が違う組を数える基準に使う。
    constexpr int bgn_binary(BinaryOp op) {
        std::string_view text = to_string(op, 1);
        for (std::size_t i = 0; i < bin_layer_len; i++) {
            for (auto t : bin_layers[i]) {
                if (t == text) {
                    return static_cast<int>(bin_layer_len - i);
                }
            }
        }
        return 0;
    }

}  // namespace brgen::nast::backend::precedence
