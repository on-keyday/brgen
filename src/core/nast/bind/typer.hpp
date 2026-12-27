/*license*/
#pragma once
#include "../node/nodes.h"
#include "../node/util.h"

#include <core/common/error.h>
#include <map>
#include <set>
#include <string_view>

// 式に型を付ける。元の src/core/middle/typing.cpp (2076 行) に当たる段の一部。
//
// 今入っているのは「他の式の型を要らない」ところまで:
//
//   リテラル      IntLiteral -> IntLiteralType など。値から直に決まる
//   Reference     解決先 (Resolution 表) の型をそのまま持ってくる
//   Paren/Identity 中身の型
//   Import        読み込んだ Module の struct_type
//   IdentType     指している宣言の型を base に入れる
//   MemberAccess  左辺の型からメンバを引く。IdentType / ImportedType の包みは
//                 剥がし、union (分岐で現れる同名 field) は共通型で引く。
//                 config は組み込みモジュール (builtin_module) の enum を
//                 普通のメンバアクセスとして引く。generic (Foo[Plain]) は
//                 メンバの型に型引数を代入して返す (substitute_type_params)
//   Binary        演算子ごと。比較は bool、算術は共通型、代入は void
//                 (元実装の typing_assign と同じ)
//   Unary         中身の型 (- と ! はどちらも型を変えない)
//   Index         base の配列型の要素型
//   Range         RangeType。基底は両端の共通型
//   Cast          変換先の型。内側の Call にも同じ型を付ける
//   BitCast       f32.from_bits(x) は f32、x.to_bits() は同じ幅の符号なし整数。Call から差し替える
//   Call          呼ぶ先の FunctionType の戻り値。callee が enum / format なら
//                 cast (元実装の call_to_cast) としてその型
//   If/Match/Cond 分岐の型をリテラル寄せしてから比べ、揃えばその型、
//                 揃わなければ void (元実装の int_type_fitting -> equal_type)
//   OrCond        全条件の共通型。範囲は基底で比べる (OrCond_common_type)
//   UnionType     候補 field の共通型を要求時に埋める (typing_union_type)
//   Sizeof        u64
//   Available     bool
//   IsError       bool
//   K.decode(..)  FallibleType (K、または失敗)。置ける場所は bind/test_check が見る
//
//   SpecialLiteral input / output は StreamType。素のものは length 無し
//                 (どの実体で呼ばれるかは format からは決まらない)。
//                 input.subrange(len) の値は length に len を確立した StreamType。
//                 get / peek は引数 0 の型リテラルが名指す型 (無ければ u8)、
//                 offset / bit_offset / remain / scope_length は u64、
//                 backward / put は void。type_of_stream_call を見よ。
//
// 入っていないもの:
//   自由メタデータ (config.url = "..")  宣言の無い名前なので解決されず型なしの
//                            まま。元実装では文位置の形が Metadata ノードに
//                            なって消える。式位置の読みはどちらにも受け皿が無い
//   generic の実体化 (monomorphize)。型付けはメンバ参照の場での代入で足りるが、
//                            サイズ計算・定数評価・instantiation ごとの requires
//                            にはフロントエンドの lowering として展開の段が要る
//                            (EBM 無改修が原則なので backend には投げない)
//
// input.endian など表に無いストリームのメンバは型なしのまま通す。能力要求の
// 検査 (peek を使う format は先読み可能な入力を要求する、の類) も意図して
// 入れていない。まず型として使い方を見てから締める。元実装の
// resolve_io_operation + IOOperation 置き換えに当たる段は nast には作らず、
// 型付けだけで済ませている。
//
// メンバの引き方は元の実装と違う。元は StructType がメンバ一覧 (fields) を
// 持っていたが、nast の StructType は base だけで、一覧は binder が
// FormatState / UnionFields 表に集めている。そこから引く。
//
// 型の付き具合は corpus driver が「typed/exprs」で出す。
//
// StructType は format / state / module ごとに 1 つで、要求されたときに作って
// 宣言側のフィールドに載せる。同じ format への参照が同じノードを指すようにする
// ためで、parse では作らない (構文からは決まらないため)。
//
// 解決先の型がまだ無ければ先にそちらを付けに行く。相互参照で戻ってくることが
// あるので、途中のものを in_progress_ で覚えて二度目は諦める。元の実装の
// recurse_detect に当たる。

namespace brgen::nast::bind {

    // 型の無い整数リテラルの型を、値が収まる最小のバイト境界幅の符号なし整数にする
    // (元の int_literal_to_int_type、src/core/middle/typing.cpp:115)。
    // `x := 0` の x の型や、リテラル同士の演算の幅。リテラルでなければ t のまま。
    Node<Type> literal_int_type(Arena& a, Node<Type> t);
    // `x := value` の x の型。t は value の型。負のリテラルは、値が収まる最小の幅の符号付き。
    Node<Type> literal_value_type(Arena& a, Node<Expr> value, Node<Type> t);
    // e が値の決まった整数で、e の型 (リテラルなら上の幅) に収まらない時、その幅で
    // 折り返した値。`x := 1 << 8` は 0 (u8)。収まるなら空。
    std::optional<ConstInt> wrapped_literal(Arena& a, SideTables& tables, Node<Expr> e);

    struct Typer {
        Arena& a;
        SideTables& tables;
        LocationError& err;

        // 型が付いた式と、付かなかった式。診断にはしない。付かない理由は
        // 「まだ実装していない種類」が大半で、入力の誤りとは限らない。
        std::size_t typed = 0;
        std::size_t untyped = 0;

        void run(Node<Module> mod);

        // 以下は実装の内側。
        std::set<std::uint32_t> in_progress_;

        Node<Type> type_of_expr(Node<Expr> e);
        Node<Type> type_of_decl(Node<Statement> decl);
        // for x in c で x に見える型。c の型から決まる。
        Node<Type> iteration_type(Node<Type> container_type);
        // 型として同じか。equivalent (構造比較) では足りないところを埋める:
        // 配列は要素が同じで、長さは定数値どうしなら値で、どちらも定数でなければ
        // 動的配列として等しい (元実装 equal_type の ArrayType 規則)。
        // 範囲は基底だけで比べる。
        bool same_type(Node<Type> l, Node<Type> r);
        // 型の包み (IdentType など) を剥がして StructType を取り出す。
        Node<StructType> as_struct(Node<Type> t);
        // struct の持ち主 (format / state / module) から名前でメンバを引く。
        Node<Statement> lookup_member(Node<Statement> owner, std::string_view name);
        Node<Type> type_of_member_access(Node<MemberAccess> m);
        // Foo[Plain] のメンバの型に現れる型パラメータを型引数で置き換える。
        // 置き換えが要らなければ元のノードをそのまま返す。env のキーは
        // TypeParameter ノードの id。
        Node<Type> substitute_type_params(Node<Type> t, const std::map<std::uint32_t, Node<Type>>& env);
        // input.get(u8) などストリームの組み込みメソッド。該当しなければ nullref。
        Node<Type> type_of_stream_call(Node<Call> call);
        // K.decode(bytes)。K が format の名前なら「K、または失敗」(FallibleType)。
        // K の値の `.decode` や、format でない物の名前は nullref。
        Node<Type> type_of_decode_call(Node<Call> call);
        // f32.from_bits(x) と x.to_bits() (ADR 0058)。違う呼び出しは nullref。
        Node<Type> type_of_bit_cast(Node<Call> call);
        struct BitCastCall {
            Node<Call> call;
            Node<Expr> target;  // 引数の数が違えば空 (bind/value_check が断る)
        };
        std::vector<BitCastCall> bit_casts_;
        // 型付けで見つけた呼び出しを BitCast に差し替える。全部の Module の型付けの後に呼ぶ。
        void replace_bit_casts(const std::vector<Node<Module>>& modules);
        Node<Type> type_of_binary(Node<Binary> b);
        Node<Type> type_of_conditional(Node<ConditionalExpr> c);
        // ブロックの値。最後の文が式ならその型。
        Node<Type> block_value_type(Node<Body> body);
        // 整数リテラルの型を相手の整数型に合わせる。合わないときは何もしない。
        // 元の int_type_fitting に当たるが、型ノードを書き換えずに結果を返す。
        Node<Type> fit_int(Node<Type> t, Node<Type> other);
        // 両方に使える型。整数どうしは幅と符号で決める。
        Node<Type> common_type(Node<Type> l, Node<Type> r);
        Node<Type> struct_type_of(Node<Statement> owner);
        Node<Type> struct_type_of_module(Node<Module> mod);
        // config が指す組み込み宣言 (enum endian / enum bit_order)。要求されたとき
        // 一度だけ合成する。loc は file 0 (lexer::builtin) = ファイルに紐づかない。
        Node<Module> builtin_module_;
        Node<Module> builtin_module();
        void resolve_ident_type(Node<IdentType> t);
        // 分岐ごとに宣言された同名 field の共通型を UnionType に埋める。
        // 元実装の typing_union_type に当たる。
        void resolve_union_type(Node<UnionType> u);
    };

}  // namespace brgen::nast::bind
