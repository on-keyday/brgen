/*license*/
#pragma once
#include "lowering.hpp"

#include <functional>
#include <string>
#include <vector>

// 分岐 (if / match) の腕の field を、値としてどう持つか。直和型を持つ言語も平らに
// 持つ言語も同じ表を引く (docs/target_api.md の約束 3)。
//
//   none      どの腕も名前のある field を持たない (検査だけの分岐)
//   flat      どの腕も同じ名前と型の field を持ち、どの腕にも入らない経路が無い。
//             普通の field にできる
//   optional  field を持つ腕が 1 つだけ。その field は「在るか無いか」になる
//   tagged    それ以外。腕ごとの値の直和
//
// 腕の本体が `error()` に届く腕は値にならないので、分け方に数えない (Arm::fails)。

namespace brgen::nast::lowering {

    enum class UnionShape : std::uint8_t {
        none,
        flat,
        optional,
        tagged,
    };

    struct UnionArm {
        Node<BodyStatement> block;
        // 腕を指す名前。.bgn の条件から作り、番号は使わない (ADR 0044)。腕を足しても
        // 他の腕の名前は変わらない。enum の member はその名前、整数の定数は 10 進の値、
        // それ以外は条件の綴り、`..` と else は `..`。
        std::string label;
        bool is_default = false;
        bool fails = false;
        // 直下の field。入れ子の flat な分岐の field も、この腕の普通の field として入る。
        std::vector<Node<Field>> fields;
        // 直下の、flat でも none でもない分岐。
        std::vector<Node<ConditionalExpr>> nested;
    };

    struct UnionInfo {
        UnionShape shape = UnionShape::none;
        std::vector<UnionArm> arms;
        // どの腕にも入らない経路があるか。
        bool fallthrough = false;
    };

    // 2 つの field の型を、その言語で同じ型として持てるか。
    using SameType = std::function<bool(Node<Field>, Node<Field>)>;

    UnionInfo classify_union(Context& c, Node<ConditionalExpr> branch, const SameType& same);

    // `match:` の腕が全部 `..` の形 (順に試して最初に読めたもの)。値がどの腕かを条件から
    // 決められない。
    bool is_trial_match(Arena& a, Node<ConditionalExpr> branch);

    // 分岐が何で決まるかの名前。match なら照合する field、if なら最初の条件に出てくる
    // 最初の名前。1 つの format に腕ごとの分岐が 2 つ以上ある時、2 つ目からの名前に使う。
    std::string union_subject(Context& c, Node<ConditionalExpr> branch);

    // 既定の腕の無い match が、照合する値の取りうる値を全部腕で覆っているか (幅は 16 ビットまで)。
    bool is_exhaustive(Context& c, Node<Match> m);

}  // namespace brgen::nast::lowering
