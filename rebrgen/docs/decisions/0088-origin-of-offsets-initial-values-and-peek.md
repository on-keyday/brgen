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

3. 先読みの field `next :u8(input.peek = true)` は、decode が値を読んで位置を進めず、encode が byte を書かない。
   encode は、次に書く field の値が next と違えば失敗する。

   - この検査は `--no-peek-check` か `config.<lang>.no_peek_check = true` で切れる。形と優先順位は `no_encode_range_check`
     と同じ。切った時は next の値が捨てられ、encode した byte 列を decode しても元の object に戻るとは限らない
     (`web/doc/content/docs/exec_model.md` の「先読みの値の検査」)。
   - 最初の範囲: next は byte に揃った整数か、その enum。次の field も、幅、符号、byte 順が同じ整数か enum。次の field が
     format なら、その最初の field を見る。
   - 次の field は生成の時に決める。間に置けるのは検査、`if`、`match`、宣言。`if` の中の field は「条件が成り立てば次の
     field」で、成り立たない時のために後ろの field も要る。決められない形は生成の時の error。
   - Kaitai、Wirespec、P4 は先読みの field を生成の時に断る。

## 動機

- x の中の `input.offset` と `input.align` は、data の先頭を 0 として数える (ADR 0070)。offset だけが外側の入力から
  数えると、同じ format の中で「位置」が 2 つの意味を持つ。
- data は組み立て直した byte 列の事がある (`input.map` の後、別の所から集めた物)。外側の入力のどこかを指す
  offset は、その時に意味が無い。
- これまでは決まっておらず、ebmgen の生成物は外側の入力を読み、nast は生成の時に断っていた。
- (初期値) 定数の field に他の値を入れた object は encode できない。なのに利用者は、magic や version を毎回自分で
  入れる必要があった (21 の言語の生成物で、定数で始まる物は 0 だった)。.bgn に 1 度書いた値は、もう 1 度書かせない。

- (先読み) `input.peek = true` は文書に「書き込み時は単に無視される」とあったが、ebmgen は整数の先読みを断っていた。
  黙って無視すると、object の next と実際の byte が食い違ったまま encode が成功し、読むと別の枝になる byte 列ができる。
- (先読み) 検査は encode ごとの比較を増やすので、要らない人は切れるようにする (operator の条件)。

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

- (先読み) decode は、長さの決まった byte 列の先読みに下げ、整数は読んだ byte から作る
  (`DecoderConverter::decode_peeked_field`)。byte 列の先読みは終端を探す loop のために、どの言語にも既にあった。足りなかったのは
  2 つ: Go (std-io) の戻し先と、Rust の `BrgenPeekReader` を loop の外でも作る事。
- (先読み) 次の field は `src/ebmgen/convert/peek.cpp` が AST から探す。検査は、次の field を書く文の前に置く
  `assert(<先に書いた物がある> || next == <次の field>)`。
- (先読み) 検査は `LENGTH_CHECK` で包み、`LengthCheckType::PEEK_VALUE` で見分ける。EBM の node と field は増やさず、enum の値を
  1 つ足した。生成器は `util::no_peek_check` を見て、包んだ文を出すか決める。
- nast: `lowering/peek` が同じ規則で次の field を探し、codec の `peeked` を Go と TS が書く。
- (初期値) Ada、Nim は定数を型の後で宣言するので、field の初期値には定数の名前でなく値を書く
  (`util::constant_in_initial_value`)。

## これは X を意味しない

- (初期値) encode が field の値を見ずに定数を書くのではない。その形は、利用者が入れた誤った値を黙って直してしまう。
- (初期値) 定数で始まる field が条件に使われていれば (`flag :u8(1)` と `if flag == 1:`)、その枝の field は、利用者が
  入れるまで無いまま。
- 入力全体から数える offset を `input = data` の中で使う方法は無い。要る形式が出た時に、別の書き方を足す。
- 手元の .bgn で、`input = data` の中に offset 付きの部分範囲がある物は 0 だった。読み方が変わる形式は無い。

- (先読み) 検査が見るのは次の field の値だけで、その値が正しいか (`next == 1` の枝を選んだ object に、その枝の field が
  あるか等) は今までの検査のまま。
- (先読み) next の後ろに field が無い形を「先読みだけして終わる」とは解釈しない。断る。

## 代替案

- 外側の入力の先頭から数える (これまでの生成物の動き): `input.offset` と食い違い、data が組み立て直した byte 列の時に
  別の所を黙って読む。
- 生成の時に断る: 安全だが、container の中に別の形式を丸ごと入れる形 (先頭からの位置を持つ物) が書けない。

- (先読み) encode で next を黙って無視する: 上の動機の通り、読むと別の物になる byte 列を作る。
- (先読み) encode が next を次の field の値で上書きする: object を書き換えるか、利用者の入れ間違いを黙って直す事になる。
- (先読み) 整数の先読みを各生成器に足す: 14 ほどの生成器に同じ物を書く事になる。byte 列の先読みに下げれば 1 か所で済む。

## 試験

- `src/test/subrange_offset_bytes.bgn` と `test/subrange_offset/run.py -k bytes_`: 読む場所。
- `test/range_short/run.py -k _bytes`: 足りない時の種類。
- (初期値) `test/initial_values/run.py`: 新しい object を、何も入れずに encode した byte 列。
- nast: `testdata/values/subrange_offset` の `InBytes`、`InBytesTwice`、`RangeInBytes`。
- (先読み) `test/peek_field/run.py` (`src/test/peek_field.bgn`、31 件): 読む値、足りない入力、next が違う object の encode。
  `--no-peek-check` を付ければ、検査を切った時の動き。
- (先読み) `test/refused/cases.json` の `peek_*`: 断る形と、その文。
- (先読み) nast: `testdata/values/peek_field`、`testdata/refused_values.bgn` の `Peek*`、`no_range_check_test.py`。
