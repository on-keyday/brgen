# `input = data` の中の offset の始まり、決まった値の field の初期値、先読みの field

## 日付

2027-01-02

## 判断

1. `input.subrange(n, offset)` が `x :T(input = data)` (ADR 0070) の中にある時、offset は data の先頭から数える。
   data の中の `data` の中では、いちばん内側の data から数える。

   - 読めるのはその data の中だけ。data の外側の入力は、offset では読めない。
   - 長さが `..` なら、data の終わりまで。
   - x を読み終われば、次の field の offset はまた外側の入力の先頭から数える。
   - 長さだけの部分範囲 (`input.subrange(n)`) は始まりを変えない。これは ADR 0061 のまま。
   - encode は ADR 0061 のまま、必ず失敗する。

2. `name :T(定数)` の field は、新しい object でその定数から始まる。初期値を書ける言語だけ。

   | | 言語 |
   |---|---|
   | 定数で始まる | Java、Kotlin、C#、Swift、Zig、Scala、Dart、PHP、Ruby、Lua、Python、Elixir、C++、Ada、OCaml、Nim、D、Julia |
   | 0 で始まる (今のまま) | Go、C、TypeScript、JavaScript、Odin、hike、LLVM、nast2go、nast2ts: 型に初期値を書けず、object を作る関数も生成していない。Rust、Rattle: `Default` を手で書く形が要るので、まだ決めていない |

   - 対象は整数、enum、bool、浮動小数の field で、値が 1 つの定数の物だけ。`T(1, 2)`、`T(1..3)`、`T(n)` は 0 で始まる。
   - 配列 (`[4]u8(0xff)`、`[4]u8("RIFF")`) は今のまま。手元の .bgn にある定数の配列は、試験用の物を除いて 0 だけ。
   - 別の文の検査 (`name == 定数`) は対象にしない。条件の中の物や、他の field に依る物と見分けにくい。
   - encode の検査は残る。違う値を入れれば、今と同じく encode が失敗する。

## 動機

- x の中の `input.offset` と `input.align` は、data の先頭を 0 として数える (ADR 0070)。offset だけが外側の入力から
  数えると、同じ format の中で「位置」が 2 つの意味を持つ。
- data は組み立て直した byte 列の事がある (`input.map` の後、別の所から集めた物)。外側の入力のどこかを指す
  offset は、その時に意味が無い。
- これまでは決まっておらず、ebmgen の生成物は外側の入力を読み、nast は生成の時に断っていた。
- (初期値) 定数の field に他の値を入れた object は encode できない。なのに利用者は、magic や version を毎回自分で
  入れる必要があった (21 の言語の生成物で、定数で始まる物は 0 だった)。.bgn に 1 度書いた値は、もう 1 度書かせない。

## 実装

- EBM の構造は変えない。`lower_runtime_state` が、`input = data` の範囲の中に、自分の RuntimeState
  (`data_state`) を作り、その `whole_input` を data の上の入力にする。中で offset を使う decode には
  これを渡す。offset を使わない範囲の生成物は変わらない。
- 各生成器は、`whole_input` の初期化で、元の入力の代わりに data の byte 列を見る
  (`util::bytes_of_own_input`)。「覚える入力」の言語でも data は全部 memory にあるので、先読みは要らない。
- byte が足りない時の種類 (ADR 0074): data の長さが決まっていれば「誤り」。data が入力の終わりまで
  (`data :[..]u8`) なら「足りない」。入力が増えれば data も長くなるため。外側に長さの決まった範囲があれば、そこで
  「誤り」になる。
- rmw は、範囲の stack で、いちばん内側の data を入力全体として使う。
- nast: TS の Reader は元から data の上に作られ、始まりも data の先頭。Go は `input = data` の所で、data から切り出す
  関数を作って渡す。Kaitai は data の先頭を指す名前が無いので、生成の時に断る。
- (初期値) EBM は変えない。`name :T(定数)` の検査は、field を指す error と、文を持たない (`check_text` が無い) 事で
  見分けられる。`util::fixed_value` が検査から定数を探し、`util::fixed_initial_value` が各言語の式にする。format の中だけで
  見える定数 (`OWN ::= 5`) は、名前でなく値を書く。
- (初期値) Ada、Nim は定数を型の後で宣言するので、field の初期値には定数の名前でなく値を書く
  (`util::constant_in_initial_value`)。

## これは X を意味しない

- (初期値) encode が field の値を見ずに定数を書くのではない。その形は、利用者が入れた誤った値を黙って直してしまう。
- (初期値) 定数で始まる field が条件に使われていれば (`flag :u8(1)` と `if flag == 1:`)、その枝の field は、利用者が
  入れるまで無いまま。
- 入力全体から数える offset を `input = data` の中で使う方法は無い。要る形式が出た時に、別の書き方を足す。
- 手元の .bgn で、`input = data` の中に offset 付きの部分範囲がある物は 0 だった。読み方が変わる形式は無い。

## 代替案

- 外側の入力の先頭から数える (これまでの生成物の動き): `input.offset` と食い違い、data が組み立て直した byte 列の時に
  別の所を黙って読む。
- 生成の時に断る: 安全だが、container の中に別の形式を丸ごと入れる形 (先頭からの位置を持つ物) が書けない。

## 試験

- `src/test/subrange_offset_bytes.bgn` と `test/subrange_offset/run.py -k bytes_`: 読む場所。
- `test/range_short/run.py -k _bytes`: 足りない時の種類。
- (初期値) `test/initial_values/run.py`: 新しい object を、何も入れずに encode した byte 列。
- nast: `testdata/values/subrange_offset` の `InBytes`、`InBytesTwice`、`RangeInBytes`。
