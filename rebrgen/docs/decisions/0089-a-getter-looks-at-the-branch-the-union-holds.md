# ゲッターは、state ではなく union が持っている枝を見る (HOLDS_ALTERNATIVE)

## 日付

2027-01-02

## 判断

state の値で枝が決まる union の field のゲッターは、state を引数に取らない。枝の条件の内、state を読む項を「union がその枝を持っているか」(EBM の式 `HOLDS_ALTERNATIVE`) に置き換える。field だけを読む項と枝の順は、今までのまま残す。

## 動機

- 前のゲッターは、decode の時と同じ state を渡されないと、黙って「無い」を返した (quic-echo の FINDINGS 7)。
  - decode した値は object の中にあるのに、読めない。
  - 利用者は decode の時の state を自分で作り直して覚えておく事になる (quic-echo の `ids := QUICState{...}`)。
- 枝は decode か setter が選んだ時に object に残っている。残っている物を見れば、state は要らない。
- 同じ .bgn から、どの言語でも同じ答えのゲッターを作る (write once generate any language code)。どの枝を持っているかは、24 の生成器が INIT_CHECK (union_get) で既に見ている。

## 具体例

```
state QUICState:
    long_packet_type :u2

format LongPacketHeader:
    version :u32
    match version:
        QUIC_VERSION_1 => match qstate.long_packet_type:
            0 => initial :InitialPacketHeader
            ...
        QUIC_VERSION_2 => match qstate.long_packet_type:
            1 => initial :InitialPacketHeader
            ...
```

```go
// 前
func (l *LongPacketHeader) Initial(qstate *QUICState) *InitialPacketHeader
// 後: version の項は残り、qstate.long_packet_type == 0 は「枝 initial を持っているか」になる
func (l *LongPacketHeader) Initial() *InitialPacketHeader
```

- 式: `HOLDS_ALTERNATIVE`。
  - `target_expr`: union の field。
  - `alternative_type`: 枝の struct の型。
  - INIT_CHECK (union_get) と同じ物を見るが、文ではなく bool の式なので、条件の中に置ける。
- 作る所: `src/ebmgen/transform/derive_property.cpp`。ゲッターが state を読む時 (条件で直に読むか、条件の中で state を読むゲッターを呼ぶ時) だけ:
  - 枝の条件を `&&` と `||` で項に分け、state を直に読む項を、その枝の `HOLDS_ALTERNATIVE` に置き換える。`!x` は、それで 1 つの項。
  - state を読むゲッターを呼ぶだけの項 (`u16(value) == 3`) は、そのまま残る。呼ばれるゲッターが state を取らなくなるので、呼ぶ所から state の引数が消えるだけ。
  - match の target が state を読む時は、`target == 値` の全体が 1 つの項。
  - field の無い枝の、state を読む項は `false` にする。後の枝は INIT_CHECK で外れるので、前と同じ「無い」になる。
  - 入れ子の property も同じ。内側の条件が読む union は外側の枝の中にあるので、その INIT_CHECK は今まで通り前に置かれる。
- ゲッターの引数から state が消える。ゲッターを呼ぶ所 (条件の中のゲッター、ADR 0072 の IS_PRESENT) からも、state の引数が消える。
- 変わらない物:
  - state を読まないゲッターの出力は、1 byte も変わらない。
    - ただ、EBM の id は使われる数で振り直されるので、state のゲッターがある .bgn では `tmp<id>` の名前と、
      いくつかの宣言の順 (tls_record の C、C++、Ada の struct など) が変わる。中身は同じ。
  - セッター、encode、decode は state を取るまま。セッターは state の条件で枝を選んで切り替える。
- 書き方: `default_codegen_visitor/visitor/Expression_HOLDS_ALTERNATIVE_class.hpp`。言語は設定を 1 つ書く (`holds_alternative_visitor`)。union_get の INIT_CHECK と同じ比べ方。
  - Go、Java、Kotlin、Scala、C#、Dart、Swift、Python、PHP、Ruby、Lua、Elixir: 型の判定。
  - C、Wuffs: `case_of_* == 定数`。C++: `std::holds_alternative`。Rust: `matches!`。Zig: tag の比較。OCaml: `match`。Odin: 型の表明 (ok を返す手続きの中)。
  - D、Julia、Nim、Ada: `kind` の比較。
  - LLVM: union が持つ、どの枝かを表す byte (`--omit-union-tag` でも、state で枝が決まる union には残る) の比較。
- 枝を見分けられない形の union は、state で枝が決まる物だけ、どの枝かを持つ。他の union は 1 byte も変わらない。
  - 「state で枝が決まる」の判定は 1 つ: `ebmcodegen::util::union_case_reads_state` (`stub/state_flow.hpp`。その union の枝の条件が state を読むか)。field の一覧は `union_fields_whose_case_reads_state`。
  - C の `--omit-union-tag`: その union の `case_of_*` は残す。文書と `--help` に書く。
  - TypeScript: union は object の `A | B` で、どの枝かを持たない。枝の object に `$kind` (枝の条件の綴り、nast2ts と同じ。`ebmcodegen::util::union_case_labels`) を足し、decode とセッターが書く。LLVM と Hike と同じく、全ての union に有り、encode とゲッターもそれを見る。`--omit-union-tag` では state で枝が決まる union にだけ残る。初めは struct に `case_of_<union>?: number` を足していたが、`$kind` に置き換えた。
  - Go の `config.go.union = "noheap"`: 全ての枝を並べた struct に `caseOf` を足す (k 番目の枝は k、無ければ 0)。
  - Hike: 全ての枝を並べた struct に `caseOf` を足す (k 番目の枝は k、無ければ 0)。LLVM と同じく、枝に field が有る union には全て有り、encode とゲッターもそれを見る (他の枝の値を書かない)。`--omit-union-tag` では state で枝が決まる union にだけ残る。
  - ebm2rmw: 枝が共有する byte の後ろに、持っている枝の番号 (2 byte、k 番目の枝は k、無ければ 0) を置く。decode、セッター、`--modify-fields`、fuzz が書き、ゲッターと値の複製と encode (ADR 0092) が見る。
  - Z3: どの枝を持つかを形にしないので、それぞれの `HOLDS_ALTERNATIVE` を名前の付いた `z3.Bool` にする。
  - 整数の bit の中の union (Go、Rust) は、どの枝かを持てないので、この式が出る所で error にする。今の .bgn には無い。

## これは X を意味しない

- 「decode の時と同じ state を渡していた前のゲッター」と、いつも同じ答えにはならない。違うのは 2 つ:
  - ゲッターに、decode の時と違う state を渡していた時。前は「無い」、後は入っている値。直したい所そのもの。
  - decode の後に、利用者が前の枝の field だけを書き換えた時。
    - 例: `if qstate.x == 1 && kind == 1: a :u8`、`elif qstate.x == 1: a :u16`。
    - x == 1、kind == 2 で decode した object は、後の枝を持っている。
    - 利用者が kind を 1 に書き換えると、前 (x == 1 を渡す) は前の枝を選び、それを持っていないので「無い」。
    - 後は前の枝を持っていないので飛ばし、後の枝の値を返す。object に実際に入っている値で、嘘の値ではない。
    - 試験: `test/holds_alternative/run.py` (C、C の `--omit-union-tag`、LLVM と LLVM の `--omit-union-tag`、Go、Go の noheap、Rust、Python、TypeScript と TypeScript の `--omit-union-tag`、Zig、Hike と Hike の `--omit-union-tag`)。
      decode していない値、後の枝の decode、その後の kind の書き換え、前の枝の decode、どの枝も選ばない decode を読む。
- decode していない object では、union はどの枝も持っていない (全言語の既定値)。前も後も「無い」。
- セッターで入れた値は、前に同じ state を渡していたのと同じ答え。
- `.bgn` に書いた `available(x)` は変わらない。今までどおり条件 (tag) を見る。

## 代替案

- ゲッターは state を取るまま、文書に「decode の時と同じ state を渡す」と書く: 黙って「無い」が返る所は残る。
- 持っていない時は error を返す: 全言語でゲッターの返り値の形が変わる。state を取る必要も残る。
- INIT_CHECK に「外れたら次の枝へ進む」種類を足す: 文なので、`&&` で field の項と組めない。
- IS_PRESENT の様な `lowered_expr` (前の条件) を持つ: state の無いゲッターでは、前の条件は書けない。
- 枝の選び方が分からない言語では、この形のゲッターを拒む: LLVM で今生成できる 18 の .bgn が生成できなくなる。
