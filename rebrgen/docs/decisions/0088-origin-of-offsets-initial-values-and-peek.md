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

## 動機

- x の中の `input.offset` と `input.align` は、data の先頭を 0 として数える (ADR 0070)。offset だけが外側の入力から
  数えると、同じ format の中で「位置」が 2 つの意味を持つ。
- data は組み立て直した byte 列の事がある (`input.map` の後、別の所から集めた物)。外側の入力のどこかを指す
  offset は、その時に意味が無い。
- これまでは決まっておらず、ebmgen の生成物は外側の入力を読み、nast は生成の時に断っていた。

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

## これは X を意味しない

- 入力全体から数える offset を `input = data` の中で使う方法は無い。要る形式が出た時に、別の書き方を足す。
- 手元の .bgn で、`input = data` の中に offset 付きの部分範囲がある物は 0 だった。読み方が変わる形式は無い。

## 代替案

- 外側の入力の先頭から数える (これまでの生成物の動き): `input.offset` と食い違い、data が組み立て直した byte 列の時に
  別の所を黙って読む。
- 生成の時に断る: 安全だが、container の中に別の形式を丸ごと入れる形 (先頭からの位置を持つ物) が書けない。

## 試験

- `src/test/subrange_offset_bytes.bgn` と `test/subrange_offset/run.py -k bytes_`: 読む場所。
- `test/range_short/run.py -k _bytes`: 足りない時の種類。
- nast: `testdata/values/subrange_offset` の `InBytes`、`InBytesTwice`、`RangeInBytes`。
