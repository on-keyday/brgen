/*license*/
#pragma once
#include "lowering.hpp"

#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

// バイト境界に乗らない field の並び (ビット群) を 1 つの整数としてまとめて
// 読み書きする。EBM の merge_bit_field に当たる。
//
// ここで畳むのは **同じ Body の中でバイト境界から始まりバイト境界で閉じる群**
// だけ (wirespec の BitGroup と同じ条件)。閉じる前に分岐・Body の終わり・
// 可変幅に当たる群は、経路を辿るか format の境界を越えないと閉じないので
// 組めない (`nast_probe bits` が閉じ方ごとに数える。example/ では 508 群中
// 350 が平ら)。
//
// 群は 1 つの整数として読み、msb なら先頭の field を上位に、lsb なら下位に
// 置く。順の決め方は bit_group.cpp の order_of (bit_order が無ければバイト順
// に従う対角、2 バイト以上の非対角は組まない)。
//
// 群の途中にある読み書きしない文 (assert / 定義 / config) は群を閉じない。
// 群はまとめて読むので、それらは群全体を読んだ後 (書く側は書く前) に置く
// ことになる。置くのは呼ぶ側。
//
// 符号つきの field は、切り出した値 part (符号なし、群の整数の幅) の符号ビット
// S = 1 << (bits - 1) を使って `<T>((part ^ S) - S)` で符号拡張する。
// **引き算は桁借りする** (負の値のとき)。符号なし型の剰余演算で計算し、T への
// cast は下位ビットを T として読み直すこと。桁借りや収まらない変換をエラーに
// する言語 (Rust の debug、Zig など) は、wrapping の演算と切り詰める変換で綴る
// (この文の形のまま素直に綴ると panic する)。

//
// 定数個の配列 `[N]T` は、N 個の field が並んでいるのと同じに扱う。T は整数か enum (何 bit でも)、
// 定数個の配列、中が field だけの format。BitGroup の fields と targets では 1 つのままで、読み書きの材料
// (BitGroupMember / RoutedBitField) が一番内側の要素ごとに 1 つになり、書き先が `arr[i]` や `arr[i].x[j]` になる。
//
// 群の中の format (`flags :Flags`、Flags は u1 が並ぶ) も同じで、中の field ごとに 1 つに
// なり、書き先が `flags.a` になる。中が field だけの format に限る: 検査や分岐は、群を
// まとめて読む形では置く所が無いので断る。順も群と同じでなければ断る。
//
// `config.type = uN` の付いた format (ADR 0052) は、format 全体で 1 つの平らな群になる
// (WordFormat)。違うのは順だけで、整数を読む byte の順と、bit を field に渡す順を別々に
// 持つ (上の「非対角は組まない」が当たらない)。

namespace brgen::nast::lowering {

    // 群に置ける配列の、一番内側の要素 (format なら中の field) の数の上限。
    // 要素を 1 つずつ展開するので、要素が多いと出力が要素の数に比例して膨らむ
    // (`[1024]u1` は nast2go で 6000 行を超えた)。これを超える数は理由つきで断る。
    inline constexpr std::size_t max_bit_array_elements = 64;

    // 1 以上の定数個の配列。
    struct FixedArray {
        Node<ArrayType> type;
        std::uint64_t count = 0;  // .bgn に書いた数。32 bit の target でも切らない
    };
    std::optional<FixedArray> fixed_array(Context& c, Node<Type> type);

    // 群の field の値から、中の整数までの 1 段。field の後に、配列なら何番目か (外側から) が続く。
    struct BitStep {
        Node<Field> field;
        std::vector<std::size_t> at;
    };

    struct BitGroup {
        enum class Close {
            flat,            // 同じ Body の中でバイト境界に閉じた
            branch,          // 閉じる前に分岐 (If / Match) に当たった
            other_statement, // 閉じる前に分岐以外の読み書きする文に当たった
            variable_width,  // 閉じる前に幅の決まらない field に当たった
            body_end,        // 閉じる前に Body が終わった
        };
        Close close = Close::flat;
        std::vector<Node<Field>> fields;
        std::uint64_t bits = 0;
        // config.type の format の群なら、その整数の型。ほかは null
        Node<IntType> word;
    };

    // 直下に `config.type = uN` のある format。整数と enum の field だけでできていれば、
    // 全体を 1 つの整数として読み書きする。対象の範囲は ebmgen (ADR 0052) と同じ。
    struct WordFormat {
        Node<IntType> type;              // 固定幅の整数でなければ null
        std::vector<Node<Field>> fields;
        std::string not_applied;         // 1 つの整数にできず、field を 1 つずつ読む理由。できるなら空
    };
    // config.type が無ければ空。
    std::optional<WordFormat> word_format(Context& c, Node<Format> fmt);
    // config.type を当てられないことを、使う人に伝える文。当てられるか、無ければ空。
    std::string word_format_note(Context& c, Node<Format> fmt);

    // Body の中のビット群を並び順に返す。閉じなかった群も閉じ方つきで返す。
    // バイト境界に乗る field が単独で並んでいるところは群にならない。
    std::vector<BitGroup> bit_groups(Context& c, Node<Body> body);

    // 分岐を跨ぐ群の経路。群の先頭から、木を辿って各経路がバイト境界で
    // 閉じるまで進めたもの (EBM の search_byte_aligned_route に当たる)。
    // nast の制御は構造化されている (If / Match / Loop だけ) ので、CFG を
    // 作らずに木の上で数え上げる。
    //
    // 分岐はそれぞれの腕へ分かれ、既定の腕 (else / `..`) が無ければ
    // 「何も読まずに分岐の後へ進む」経路も足す。腕の終わりで開いていれば
    // 分岐の後へ戻って続ける。
    struct BitRoute {
        enum class End {
            closed,           // バイト境界で閉じた
            variable_width,   // 閉じる前に幅の決まらない field
            loop,             // 閉じる前にループ
            other_statement,  // 閉じる前に読み書きする分岐以外の文
            body_end,         // 閉じる前に最初の Body が終わった
        };
        End end = End::closed;
        std::vector<Node<Field>> fields;
        std::uint64_t bits = 0;
        // 閉じた経路の続き。閉じた位置から先に読む文の場所を内側の Body から
        // 順に。閉じた後にまた群の field を読む経路を見つけるのに使う。
        struct Resume {
            Node<Body> body;
            std::size_t index = 0;
        };
        std::vector<Resume> rest;
    };

    // body の statements[start] (群の先頭の field) から経路を数え上げる。
    std::vector<BitRoute> bit_routes(Context& c, Node<Body> body, std::size_t start);

    // 分岐を跨ぐ群。経路ごとに field の位置は静的に決まるので、その field を読む
    // 前に要るバイトも、書いた後に書き終わるバイトも位置ごとに静的に決まる。
    //
    // 経路で位置が変わる field (腕の長さが違い、腕の後で合流する —
    // `sel :u4 / if sel == 0: a :u2 else: b :u10 / t :u2 / c :u8` の t と c) は、
    // 位置ごとに 1 つずつ載せ、dynamic を立てる。呼ぶ側は群の先頭からのビット位置を
    // 実行時の変数に持ち (field を読み書きするたびに offset + bits を入れる)、
    // その値で載せた位置のどれかを選ぶ (EBM の multi_route_merged は位置を実行時に
    // 持つ。ここは位置の候補が静的に有限なので、候補ごとに静的な形を使う)。
    //
    // バイトを持つのは呼ぶ側。位置ごとに、読む前に bytes へ揃えておく範囲と、
    // 書いた後に出してよい範囲を返す。範囲は群の先頭からのバイト番号。経路の
    // 手前の field がその位置まで読み (書き) 終えているので、位置だけで決まる。
    struct RoutedBitField {
        Node<Field> field;
        std::optional<std::size_t> element;  // bit の配列の要素か、中の format の field の番号
        std::size_t field_offset = 0;        // field の先頭の位置 (配列でなければ offset と同じ)
        std::size_t offset = 0;  // 群の先頭からのビット位置
        std::size_t bits = 0;
        std::size_t fetch_from = 0, fetch_to = 0;  // 読む前に揃えておくバイト
        std::size_t flush_from = 0, flush_to = 0;  // 書いた後に書き終わるバイト
    };
    struct RoutedBitGroup {
        std::vector<RoutedBitField> fields;  // 位置の順 (同じ field が位置ごとに複数載ることがある)
        std::uint64_t max_bytes = 0;         // 一番長い経路のバイト数
        bool lsb = false;                    // 先頭のビットを下位に置くか
        bool dynamic = false;                // 経路で位置が変わる field がある
        // 群が分岐の腕の中で始まるなら、その分岐。バイトの置き場所は腕より外、この分岐の
        // 前に要る。field から始まるなら null
        Node<ConditionalExpr> opens_in;
    };

    // body の statements[start] から始まる群を経路で調べて組む。組めなければ
    // 空を返し、理由を why に置く。
    std::optional<RoutedBitGroup> routed_bit_group(Context& c, Node<Body> body, std::size_t start, const char** why);

    // fields[index] を bytes から読む。bytes[offset + fetch_from .. fetch_to) は
    // 呼ぶ側が先に読んでおくこと。
    Node<Body> lower_routed_bit_decode(Context& c, const RoutedBitGroup& g, std::size_t index, Node<Expr> target,
                                       Node<Expr> bytes, Node<Expr> offset);

    // fields[index] を bytes へ OR で重ねる。bytes は群の前に 0 で埋めておく
    // こと。書いた後 bytes[offset + flush_from .. flush_to) を出してよい。
    // target が null なら期待値を、それも無ければ何も重ねない (0 のまま)。
    Node<Body> lower_routed_bit_encode(Context& c, const RoutedBitGroup& g, std::size_t index, Node<Expr> target,
                                       Node<Expr> bytes, Node<Expr> offset);

    // format の中の field がどの群に属すか。バックエンドが field ごとに引く表。
    //
    // format の Body を先頭から歩き、バイト境界にいる所でバイト境界に乗らない
    // field に当たったら、そこから群を作る: 同じ Body の中で閉じれば平らな群、
    // 閉じる前に分岐に当たれば分岐を跨ぐ群。腕の中で始まって分岐の後で閉じる群
    // (`if k == 0: a :u4 else: c :u4 / b :u4`) は、分岐から始まる群として組む。群に入った field は (腕の中や
    // 分岐の後にあっても) その群の一員として載り、歩く側はもう触らない。
    //
    // 組めない群の field は理由つきで載る。群が閉じないと、その後の位置は
    // 静的に分からない — 同じ Body の残りと、それを囲む Body の残りの field は
    // (バイト幅でも) 「手前の群が閉じない」で載る。平らな群が組めないだけ
    // (64 ビット超など) なら閉じてはいるので、後ろの位置は分かる。
    //
    // 載らない field はバイト境界から読む普通の field。
    struct BitPlace {
        enum class Kind {
            flat,     // flat[group].fields[member]
            routed,   // routed[group].fields[member]
            refused,  // why に理由
        };
        Kind kind = Kind::refused;
        std::size_t group = 0;
        std::size_t member = 0;
        const char* why = nullptr;
    };
    struct BitLayout {
        std::vector<BitGroup> flat;
        std::vector<RoutedBitGroup> routed;
        std::map<std::uint32_t, BitPlace> places;  // field の id から

        const BitPlace* find(Node<Field> f) const;
        // 組めない field が 1 つも無い。
        bool complete() const;
    };

    // fmt の Body (入れ子の format の中は含まない) の表を作る。
    BitLayout bit_layout(Context& c, Node<Format> fmt);

    // ---- データの形 ----
    //
    // 下の lower_* は文 (代入) を組むが、文を組まずに材料だけ欲しい側がある:
    // 言語が整数の読み書きを native に持っている (Go の binary.BigEndian) か、
    // 代入ではなく式で値を組む (関数型) か、宣言に直す (wirespec の bits)。
    // そういう側はここから位置と shift と mask を取り、自分の形で綴る。
    // 文の形 (lower_*) はこのデータから組める既定の 1 つ。

    // 平らな群の材料。群を bytes バイトの 1 つの整数として読み (2 バイト以上は
    // byte_order で)、各 field を (値 >> shift) & mask で切り出す。
    struct BitGroupMember {
        Node<Field> field;                   // 中の format の field ならその field
        std::optional<std::size_t> element;  // 整数か enum の 1 重の配列の、要素の番号
        // 群の中の format の field か、2 重以上の配列の要素なら、群の field からそこまで。ほかは空
        std::vector<BitStep> path;
        std::size_t ordinal = 0;  // 群の field 1 つから組んだ材料の中の番号
        Node<Type> type;  // field (配列なら要素) の型 (enum ならその enum)
        bool is_enum = false;
        bool is_signed = false;  // 切り出した後に sign_bit で符号拡張する (冒頭の注記)
        std::size_t bits = 0;
        std::size_t shift = 0;
        std::uint64_t mask = 0;
        Node<Expr> expected;  // `f :u3(0)` の期待値。無ければ null
    };
    // 符号ビット (切り出した値の中の位置)。bits は 1..64。
    constexpr std::uint64_t sign_bit(std::size_t bits) {
        return std::uint64_t(1) << (bits - 1);
    }
    struct BitGroupShape {
        std::size_t bytes = 0;
        Endian byte_order = Endian::big;
        bool lsb = false;
        // bit 順が実行時か target で決まるバイト順に従う 1 バイトの群。lsb / shift は
        // msb の形で、読み書きの文 (lower_bit_group_*) は IsLittleEndian で両方に分ける。
        // config.type の群では 2 バイト以上のこともあり、byte の順も両方に分ける。
        bool follows_byte_order = false;
        std::vector<BitGroupMember> members;
    };

    // path のある物を並びの順で。f が整数か enum か、その 1 重の配列か、群の中に置けない物なら空。
    std::vector<BitGroupMember> nested_bit_members(Context& c, Node<Field> f);

    // 群の中には置けるが、全体が byte に揃わない format の bit 数。byte 単位の IO では単独で
    // 読み書きできないので、生成するのは型だけになる。揃う format と、群の中にも置けない
    // format は空。
    std::optional<std::size_t> bits_without_codec(Context& c, Node<Format> fmt);
    std::string no_codec_message(std::string_view name, std::size_t bits);

    // base (path の先頭の field の値) の中の、path の最後の所を指す式。
    Node<Expr> nested_bit_ref(Context& c, std::span<const BitStep> path, Node<Expr> base);

    // 組めなければ空で、理由は why。
    std::optional<BitGroupShape> bit_group_shape(Context& c, const BitGroup& g, const char** why);

    // 断る理由の種類。byte 単位の IO で表せない形 (format が byte に揃わずに終わる、
    // 群の途中で byte を読み書きする、群の中の可変幅、経路が byte に揃わない。
    // ADR 0046 の bit 単位の参照意味論の側) と、この lowering がまだ組めない形を分ける。
    enum class BitRefusal {
        not_byte_io,
        not_yet,
    };
    BitRefusal bit_refusal_kind(const char* why);
    // バックエンドが出す文。理由の種類を先に置く。
    std::string bit_refusal_message(const char* why);

    // 分岐を跨ぐ群の fields[index] の材料。群のバッファの [first, first + n)
    // バイトを 1 つの整数として読み (lsb ならリトル、msb ならビッグ)、
    // (値 >> shift) & mask で切り出す。
    struct RoutedSpan {
        std::size_t first = 0;
        std::size_t n = 0;
        std::size_t shift = 0;
        std::uint64_t mask = 0;
        BitGroupMember member;
    };

    std::optional<RoutedSpan> routed_span(Context& c, const RoutedBitGroup& g, std::size_t index);

    // 組めない理由。組めるなら null。下の 2 つが null を返すのはこれが
    // null でないとき (と、targets の数が合わないとき) だけ。
    const char* bit_group_refusal(Context& c, const BitGroup& g);

    // 群をまとめて読む。targets は fields と同じ並びの書き先で、null なら
    // その field は読み捨てる。
    //
    //   bits<id> := <群全体を整数として読んだ値>
    //   f0 = <T0>((bits<id> >> s0) & m0)
    //   ...
    //
    // 組めなければ null。理由は bit_group_refusal が返す。
    Node<Body> lower_bit_group_decode(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                      Node<Expr> bytes, Node<Expr> offset);

    // 群をまとめて書く。target が null の field は期待値があればそれを、
    // 無ければ 0 を書く。
    //
    //   <(<U>(f0) & m0) << s0 | ... を整数として書く>
    Node<Body> lower_bit_group_encode(Context& c, const BitGroup& g, std::span<const Node<Expr>> targets,
                                      Node<Expr> bytes, Node<Expr> offset);

}  // namespace brgen::nast::lowering
