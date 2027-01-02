# 検査をしない encode は、名前の違う 2 つ目の関数にする

## 日付

2027-01-02

## 判断

`ebmgen --encode-without-checks` の時だけ、format ごとに `encode_without_checks` を足す。decode が断る packet を
わざと書くための物で、受け手の試験、fuzz の種、decode が断る事の確かめに使う。option が無い時の出力と、
1 つ目の `encode` は 1 byte も変わらない。

| | `encode` | `encode_without_checks` |
| --- | --- | --- |
| .bgn の検査 (`x == 3`、`x :u8(3)`)、`error(...)`、値を使わない fn の呼び出し | 失敗 | 飛ばす |
| `[n]u8` や `[4]u8` と違う数の要素 | 失敗 | 有る要素を全部書く。n は入っている値のまま |
| 名前のある文字列の field (`magic :"PNG"`) | .bgn の文字列を書く | field に入っている byte を書く |
| `input = data` (ADR 0070) | data と n を作り直す | 入っている data と n を書く |
| `input = input.subrange(n)` | 書いた長さが n でなければ失敗 | 書いた分をそのまま出す |
| 入れ子の format、自分で書いた `fn encode()` と、その中の `output.put` | | 中も `encode_without_checks` を呼ぶ |
| 書く先の不足、無い添字、選ばれた腕の値が無い union | 失敗 | 同じ失敗 |
| 幅に入らない値 (u4 の 20) | 失敗 | 同じ失敗 |

2 つ目は encode の横に並ぶ。名前は言語の書き方に合わせる。

| 言語 | 名前 |
| --- | --- |
| Go | `AppendWithoutChecks(buf) ([]byte, error)` の 1 つだけ。試験用なので、`Write` や `EncodeSlice` の分は作らない |
| Ada | `Encode_Without_Checks` |
| hike | `EncodeWithoutChecks` |
| Java、Scala、C#、Kotlin、Swift、Dart、PHP | `encodeWithoutChecks` |
| TypeScript | `<format>_encodeWithoutChecks` |
| Nim、D | `encodeWithoutChecks` と `encodeWithoutChecksTo` |
| OCaml、Elixir、Julia | `encode_without_checks` と、encode に有る別の形 (`_to`、`_exn`、`_to_iodata`、`!`) |
| Odin | `encode_without_checks_<format>`、`encode_without_checks_into_<format>`、`append_without_checks_<format>` |
| C、LLVM | `<format>_encode_without_checks` |
| C++、Rust、Rattle、Zig、Python、Ruby、Lua | `encode_without_checks` |

引数と戻り値は、どれも横に並ぶ `encode` と同じ。.bgn に同じ名前 (綴りの違う `encodeWithoutChecks` なども) が有る時は
ebmgen の error にする。`--very-slow-bit-ops` と一緒に使える。

## 動機

- **write once generate any language code**: 壊れた packet を作る code を言語ごとに手で書かなくて済む。
- ebmgen で関数を複製するだけにし、生成器には新しい形を渡さない (ADR 0046 と同じ場所)。

## 迷った所

- **幅に入らない値は失敗のまま。** u4 に 20 という packet は存在しない。下の 4 bit を書くと、頼んだ物と違う packet が
  黙ってできる。4 を書きたい人は 4 を入れれば良い。
- **要素は有るだけ書く。** n に合わせて切る、0 で埋める、は「長さが合わない packet」を作る目的に反し、入れていない byte が出る。
- **名前のある文字列は field の値を書く。** 「合わない magic」を作る唯一の道。代わりに、object を 0 から作る時は magic も
  自分で入れる必要がある (decode した object には入っている)。名前の無い文字列は、値の置き場が無いので .bgn の通りに書く。
- **自分で書いた `fn encode()` の検査も飛ばす。** 書いた場所で意味が変わると、読む人に分からない。
- **値を返す fn の中の検査は残る。** その値が無いと続きを書けない。検査や配列の長さ (`[half(n)]u8`) の中だけで使う時は、
  呼び出しごと飛ばす。中身が検査だけの `if` と `match` も、条件ごと飛ばす。何かを書き換える fn の呼び出しは飛ばさない。

## これは X を意味しない

- **memory の約束を外す、という意味ではない。** Rust の `unsafe` や `_unchecked` と読まれないよう、その語は名前に使わない。
- どんな byte 列でも書ける、という意味ではない。bit の途中にある配列 (`[3]u4` など) の要素の数は今と同じに検べる。
  要素を 1 つずつ bit の位置に置いているため。
- decode が必ず断る、という意味ではない。checksum の様に encode も decode も検べない物 (ADR 0026) は、どちらの関数でも同じ。
- encode が見落とす物まで見つける、という意味でもない。TypeScript、hike、LLVM の encode は、union に別の腕の値が
  入っていても気付かず、無い field を 0 と書く。2 つ目も同じ物を書く。
- 必ず終わる、という意味ではない。.bgn の検査が loop の終わりを保証している時 (`n < 128` の後の `half(i) < n`) は、
  その検査を通らない値で loop が終わらない事がある。
- 速くするための物ではない。本番の送信には使わない。

## 代替案

- **encode に引数を足す**: 全部の呼び出しの形が変わる。付け忘れも付けっぱなしも気付きにくい。
- **生成の時に検査を消すだけ (1 つ目を置き換える)**: 正しい packet を書く code と同じ program に入れられない。

## 確かめ方

`test/encode_without_checks/run.py`: 壊した値を 2 つ目で書き、byte 列が期待の通りか、encode がそれを断るか、decode が
その field の名前で断るかを、26 言語で見る。

`test/encode_without_checks/unictest.py -l <言語>`: 既存の unictest を option 付きで、.bgn ごとに 1 入力だけ流す。全部の
format で compile が通り、1 つ目の encode が変わらない事を見る。CI では Python、Go、C++、TypeScript。
