# nast2kaitai は nast の木から .ksy を書き、書けない形は断る

## 日付

2026-12-30

## 状態

採用 (最初の版)。表の「確かめた」は ksc 0.11 で compile し、Python と Ruby の runtime で動かした事。2027-01-01 から Java でも動かす (下の「値の幅」)。

## 判断

1. nast の木を直接見る。解析の表 (`FormatState` `FieldEndian` `TypeSize` `ConstantValue` `Resolution`) と、
   要る時に呼ぶ lowering (`union_shape` `follow` `available` `predicate` `offset_range` `endian_variable`) を使う。
   文に下ろした形 (`field_io` `bit_group`、EBM) は使わない。
2. .ksy で同じ意味にできない形は、行つきの error で断る。
3. Kaitai が .bgn より緩い所 (読み残し、負の回数、後から読む instance) には、検査を足して同じ失敗にする。
4. 検査は Python の runtime で decode し、ebm2python の値と全 field を比べる。Ruby と Java の値は Python の値と比べる。

## 動機

- **write once generate any language code**: .ksy は宣言なので、`[len]u8` や `match` のまま渡すと、読める .ksy になる。
  文に下ろした読み方からは戻せない。lowering は元の木を残すので (ADR 0003)、必要な物だけ使える。
- json2kaitai は書けない物を黙って落とす。unictest の 317 source のうち ksc を通るのは 110 で、
  2286 入力のうち、失敗すべき物を含めて期待どおりなのは多くて 186。

## .bgn の形と .ksy

| .bgn | .ksy | 確かめた |
| --- | --- | --- |
| `u8..u64` `i8..i64` `f32` `f64` | `u1` `u2` `s4` `f8` など | ○ |
| bit field (msb から) | `bN`。`b1` は真偽値なので、式の中では `.to_i` | ○ |
| bit field (lsb から、little endian) | `meta/bit-endian: le` | ○ |
| 上の 2 つ以外の bit の並び | 1 つの整数で読み、instance で切り出す (`config.type`、ADR 0052)。それ以外は error | ○ |
| 幅が 8, 16, 32, 64 でない符号つき | 符号なしで読み、instance で符号を付ける | ○ |
| bit の続きが format の境をまたぐ | error。Python は続きから、Ruby は byte の頭から読む | ○ |
| endian の固定の切り替え | field ごとに `u2le` / `u2be` | ○ |
| 動的な endian | `type: {switch-on: 条件, cases: {true: u4le, false: u4be}}` | ○ |
| 動的な bit の並び | error | |
| `if` / `match` | 腕の field を並べ、それぞれに `if`。型には分けない (順は下の「腕の順」) | ○ |
| 腕ごとに同じ名前の field | `名前_腕` を並べ、`名前` の instance で選ぶ (下の「腕の名前」) | ○ |
| 腕が全部 `..` の `match:` (順に試す) | error | |
| `available(x)` | 腕の条件の式 | ○ |
| `[式]T` | `size` か `repeat: expr`。`repeat-expr` は負でも通るので検査を足す | ○ |
| `[..]T` | `size-eos` / `repeat: eos` | ○ |
| `[..]T` の後ろに固定長の field | byte 列は `size: _io.size - _io.pos - N`。要素の列は、残りが N byte になるまでの `repeat: until`。1 つも無い時も読めるように、列だけを持つ型を挟む | ○ |
| 後ろに文字列がある `[..]u8` (1 byte) | `terminator` と `consume: false` | ○ |
| 同じく 2 byte 以上の文字列 | error。ksc は 1 byte だけ受ける | ○ |
| 後ろに文字列がある `[..]Format` | 要素の型に先を見る instance を足し、`repeat: until`。1 つも無い時は項目ごと無い | ○ |
| 長さの無い配列の、0 byte になりうる要素 | 始めの位置を instance に取り、進まなければ失敗にする (無いと終わらない) | ○ |
| 末尾の `[..]T(v)` (ADR 0055) | error。再帰の instance は ksc が型を決められない | ○ |
| 配列の配列 | 行の型を 1 つ作る | ○ |
| `input.subrange(n)` | `size: n` と `type`。読み残しは通るので `_io.eof` の検査を足す (ADR 0060) | ○ |
| 整数や enum 1 つだけを範囲から読む | 値だけを持つ型を挟み、`raw.value` を読む instance にする。読み残しは失敗 | ○ |
| `input.subrange(n, off)` | `io: _root._io` と `pos` の instance。読まれるまで失敗しないので、使う検査を足す (ADR 0061) | ○ |
| `input = data` | data の始めの位置を instance に残し、`pos` と `size` でもう一度読む。同じく検査を足す | ○ |
| `input.map(f)` | `f` が鍵との xor の時だけ `process: xor(鍵)`。他は error | ○ |
| 再帰 | そのまま | ○ |
| enum | `enums` と `enum:`。知らない値は整数のまま。`is_defined` は `valid: {in-enum: true}` | ○ |
| 1 つの式で終わる fn、`if` / `match` で値を返す fn | 呼ぶ所に式として展開 | ○ |
| 要素を条件まで読む自前の `decode` | `repeat: until` (下の「自前の decode」) | ○ |
| まっすぐ進む自前の `decode` (loop が無く、field をちょうど 1 度入れる) | 読む順の項目と、計算する field の instance (同上) | ○ |
| 整数を 7 bit ずつ、上限つきで読む自前の `decode` (LEB128 など) | byte の列と、値を組む instance (同上) | ○ |
| 他の自前の `decode`、fn の中の loop と代入 | error | |
| 必ず `error(..)` で終わる腕 | 後ろを読まないので、bit の位置も state も他の腕と合わせない | ○ |
| 条件だけの行 (assert) | 直前の field の `valid`。使えない時は `{size: 0, valid: {expr: ..}}`。bit の途中では前者だけ | ○ |
| `error("..")` | その経路の `if` と `valid: {expr: 'false'}` | ○ |
| state variable | 書くたびに別の名前の値にし、読む format に `params` で渡す (下の「state」) | ○ |
| state variable が配列の要素ごとに変わる | error | |
| format の中の `return` | 後ろの項目を、return しない側の腕に移す。そういう腕が 2 つ以上なら error | ○ |
| 動的な endian の enum | 整数で読み、instance で enum にする (ksc は `switch-on` に `enum` を受けない) | ○ |
| `.length` `.offset` `.align` | `.size`、`_io.pos`、`size: (-_io.pos) % n` | ○ |
| `/` `%` (符号つき) | runtime は小さい方に丸めるので、0 の方向になる式にする (ADR 0056) | 丸めの違いだけ |
| 型の幅を超える計算 | 式は桁あふれしないので、値の範囲を調べ、超えうる時だけ mask を足す | ○ |
| 引き算で決まる長さが負になる時 | 型の幅で回さず、負のまま失敗させる | ○ |
| `f16`、64 bit を超える整数 | error | ○ |

名前は `^[a-z][a-z0-9_]*$` だけなので小文字の snake_case にし、元の名前を `-orig-id` に残す。
変えた後の名前が重なる時は、2 つの名前を挙げて error にする (番号は付けない、ADR 0044)。

## 入口の format

.ksy の一番外は 1 つの型なので、`--root`、`config.kaitai.root("名前")`、ファイルの最後の format の順で選び、
どれで選んだかと、入らなかった format の名前を `doc:` に書く。
最後の format が別の format の一部なら入口ではないので、error にして `--root` を求める。

## 腕の名前

同じ名前の field が 2 つ以上の腕にある時だけ、.ksy の名前を `名前_腕` にする。腕の名前は、比べる値
(`match kind:` の `1 =>` なら `value_1`、enum なら member の名前) か条件 (`if kind == 1:` なら `value_kind_1`) を
小文字の snake_case にした物で、`else` と `..` は `value_else`。内側の腕の名前だけで重なるなら、外の腕の名前も前に足す。
元の名前 `value` は、通った腕の値を選ぶ instance になるので、.ksy を使う人は腕を気にせず `value` を読める。
腕ごとに型が違って 1 つに選べない時は、この instance を作らない。1 つの腕にしか無い field の名前は変えない。

## 腕の順

ksc は、bit の並びの後に byte を読む項目がある時、byte に揃える命令をその項目の `if` の外に置く。Python と Java だけは
読む時に揃える。だから、腕が byte の途中で始まるか終わると、通らない腕の byte の項目が、通る腕の残りの bit を捨てる。
これは Python では見えない (最初に書いた版は Python で誤り 0、Ruby で 16 入力が違った)。

通る腕は 1 つなので、違う腕の項目の順は入れ替えてよい。全部の腕の始めの bit、byte の頭から頭まで、終わりの bit の順に並べる。
どこでも揃わない腕と byte を読む腕が並ぶ時は、正しい順が無いので error にする。

## state

.ksy の値は変わらないので、state の field は、書く所ごとに `state_field_1` `state_field_2` という instance になる。
field の値をそのまま書く時も instance を作る。腕の中で書いたら、腕の後に、通った腕の値を選ぶ instance を作る。
format が書く前に読む field は、その型の `params` になり、読む項目が `type: item(state_field_1)` で渡す。
中の format が書いた値は、`item.state_field_1` を読む instance で受け取る。
何が `params` に要るかは中の format を見ないと決まらないので、変わらなくなるまで全体を書き直す。

- 入口の format が書く前に読む state も `params` になる。使う人が値を渡す。`doc:` に名前を書く。
- 配列の要素が読んで書く state (前の要素の値を使う) は error。要素が書いただけの state は、後で読む時に error。
- 型に入らないかもしれない値の代入は error。条件の中の state は、その条件を書いた所での値を使う。

unictest で state を使う 29 の入口 (172 入力) のうち、外から読むだけは 27 入力、まっすぐ書いて後ろで読む物が 131 入力、
要素ごとに変わる物が 14 入力だった。読むだけの物に限らず、両方を書けるようにした。

## 値の幅

Python と Ruby の整数に幅は無いので、この 2 つだけの検査では、次の誤りが見えなかった。Java を足すと、Python で通る
1785 入力のうち 127 が違った。どれも ksc 0.11 の出力の性質で、.ksy の書き方で避ける。

- ksc は型の違う整数の演算を 32 bit の int と見る。値の範囲が 32 bit を超える演算は、項と instance の値の両方に
  `.as<s8>` (2^63 以上になりうるなら `.as<u8>`) を付ける。片方だけでは足りない。C++ と C# でも同じ所が同じ値に
  壊れ、同じ書き方で直る (手元で 6 つの式を 1 度だけ確かめた。runtime でなく、読むだけの小さい代わりを使った。CI には無い)。
- `if` の付く field と instance は Java で object になり、`==` は同じ object かを比べる。片方に `.as<s8>` を付ける。
- `repeat-expr` の式は、Java では要素を 1 つ読むごとに計算し直される。`_io.pos` を見る式は instance に置く。
- `repeat-expr` の `&` `|` `^` には括弧が付かず、`i < n & 15` になる。`.as<s8>` で 1 つの値にする。
- `repeat: until` の項目の `valid` は、Java では compile できない。検査に落ちた要素でも止まるようにし、
  最後の要素 (`items.last`) を次の項目で調べる。
- Java の予約語と `java.lang.Object` の method の名前は、後ろの `_` が落ちるので、`class_field` のように `_field` を付ける。

- 名前の無い番号の enum は Java で null になり、`kind.to_i` は例外になる。番号を式で使う enum の field だけは、
  番号のまま `kind_raw` に読み、`kind` を enum の instance にする。式は `kind_raw` を使う。腕ごとに同じ名前の field と
  配列の要素の enum は `.to_i` のまま。
- 符号なしの右 shift は、Java では上の bit が 1 の時に 1 が入るので、2^63 以上になりうる値では mask を足す。

残る違いは known.json の `java` に入力の名前で書く。

- 符号なしの整数が無い言語 (Java) では、u64 の 2^63 以上は負の値になり、大小の比較と割り算の結果も変わる。
  配列の個数だけは、0 個と読んで通ってしまうので、検査を足して失敗にする。
  失敗にならず、黙って違う結果になる入力は 1 つ: `unsigned_length_compare.bgn` の `unsigned_length_compare_2p63_cut`
  (`i >= data.length` の i が 2^63。後ろの field の byte が足りず失敗すべき所を、Java では条件が偽になって通る)。

## 自前の decode

次の 3 つの形に完全に合う `fn decode` だけを書く。文が 1 つでも多いか違えば、自前の `decode` として断る。
似た形を推測で直さない。

### 要素を条件まで読む: `repeat: until`

```
items :[]T            # [..]T でもよい。format の field はこれだけ
fn decode():
    for:
        b := input.get(T)
        items[items.length] = b
        if <b だけを見る条件>:
            break
```

条件は 2 つ以上あってもよく、足す文は条件の後でもよい。ただし、どの道でも要素を 1 度ずつ足す事。
条件の式が失敗しうる時 (別の腕の field を読むなど) は、その検査に落ちた要素でも止め、最後の要素を次の項目で調べる。

要素だけから計算する変数 (`last ::= b.kind == 0`) は間にあってよく、使う所にそのまま書く。

結果は .bgn の field と同じく要素の配列で持つので、ebm2python と同じ形になる。

### まっすぐ進む: 読む順の項目

```
length :u16                            seq:
fn decode():                             - {id: data, type: u1}
    data ::= input.get(u8)               - {id: data2, type: u1, if: not (data < 0xf0)}
    if data < 0xf0:                →   instances:
        length = data                    length_data_240: {value: data, if: data < 0xf0}
    else:                                length_else: {value: .., if: not (data < 0xf0)}
        data2 ::= input.get(u8)          length: {value: 'data < 0xf0 ? length_data_240 : length_else'}
        length = (data & 0xf) << 8 | data2
```

`fn decode` の本体を、format の本体と同じ形 (並んだ field と分岐) に書き直し、後は普通の format と同じに書く。
だから腕の順、腕の名前、state、endian の切り替えの規則はそのまま効く (`straight.hpp`)。

- `x = input.get(T)` は項目。T が field の型と違う時と、読んだ値の変数は、`-orig-id` の無い項目にする (.bgn の field ではない)。
- 他の式を入れる field は instance。型に入らないかもしれない値は error。
- 書いてよい文は、読む事、field か state に入れる事、変わらない変数、`if` / `match`、条件だけの行、`error(..)`、
  文字列だけの行、`input.endian = ..`、値の無い `return`。
- field は、失敗しないどの道でもちょうど 1 度入れる。2 度入れる、入れない道がある、入れる前に読む (fn の中で読む時も) のは、
  どれも自前の `decode` として断る。.bgn では入れない field は 0 だが、.ksy には「無い」しか無い。
- 式の中で読むのは、cast の中の 1 回だけ。条件や計算の中の `input.get` は、読む順が式の評価の順になるので断る。
- format の field は数、enum、format だけ。配列や、分岐の中の field があれば断る。

### 整数を 7 bit ずつ読む: byte の列と、値を組む instance

```
value :u32                                 seq:
fn decode():                                 - {id: value_bytes, type: varint_octet(_index),
    shift := 0                                  repeat: until, repeat-until: _.b < 0x80}
    for:                                   instances:
        b := input.get()               →     value: (value_bytes[0].b & 0x7f) | (value_bytes.size > 1 ? .. << 7 : 0) | ..
        shift < 28 || b <= 0x0f            types:
        value = value | u32(b & 0x7f) << shift   varint_octet: {params: [index], seq: [{id: b, type: u1,
        if b < 0x80:                                valid: {expr: index < 4 or b <= 15}}]}
            break
        shift = shift + 7
```

- 受けるのは、下の桁から (`value | x << shift`) と上の桁から (`(value << 7) | x`) の 2 つ。値は変数に組んでもよく、
  loop の後に 1 つの式で field に入れてよい (avro の zigzag)。回数の field (`len`) は `value_bytes.size` から計算する。
- 回数の上限、止まる条件、最後の byte に許す値は、文の形から推測しない。生成の時に、loop を 1 回ずつ byte の 256 個の値で
  実行して決める。止まるのがちょうど 0x80 の bit の無い byte で、途中の byte に別の条件が無く、10 回以内に必ず終わる時だけ書く。
- 上限が無い物 (`leb128_test.bgn` の `Varint`) は断る。値が 64 bit からあふれ、何 byte でも読むので、同じ意味の .ksy が無い。
- 読む byte を最大の回数だけ項目として並べる形 (`b0` `b1` ..) は使わない。無い byte の項目が `if` で並び、読みにくい。
- instance の項は最大の回数だけ並ぶ。Kaitai の式は繰り返せない。

## 測った数

unictest の 2288 入力のうち (最初の版 → state と `return` → 範囲から読む scalar → 要素を条件まで読む `decode` → まっすぐ進む `decode`)。
最後の数は入力が 2304 の時で、整数を 7 bit ずつ読む `decode` を足した物:

| | 入力 |
| --- | --- |
| Python で期待どおり (全 field の値が ebm2python と同じか、両方が失敗) | 1579 → 1707 → 1717 → 1747 → 1785 → 1850 |
| 値か成否が違う | 0 → 0 → 0 → 0 → 0 → 0 |
| nast2kaitai が断る | 706 → 578 → 568 → 538 → 500 → 451 |
| ebm2python が無く、比べられない | 3 → 3 → 3 → 3 → 3 → 3 |

1850 のうち Ruby でも同じなのは 1847、Java でも同じなのは 1840。Ruby の残りの 3 は ksc の誤りで、`b1` の配列に真偽値でなく整数が入る。
json2kaitai は、同じ比べ方で 152 (入力が 2286 の時)。断る理由は format ごとに `test/kaitai_decode/known.json` にある。

## 検査

- `rebrgen/test/kaitai_decode/run.py`: unictest の入力を、ksc の Python、Ruby、Java で decode する。Python は `-orig-id` のある
  field を ebm2python の値と 1 つずつ比べ、Ruby と Java は Python と比べる。数は「期待どおりの入力 / 全入力」で、断った format の
  入力も分母に入れる。断る format が増えても減っても、`known.json` と違えば失敗する。
- encode し直さないので、unictest とは別の CI の job (`kaitai`) にする。
- `src/core/nast/test/declarative_refused_test.py`: 断る文と場所、入口の選び方、腕の名前と順。

## これは X を意味しない

- encode は対象外。Kaitai の書き込みは一部の言語だけ。
- 他の言語でも動くとは限らない。ksc が受けた数は、書けた .ksy 615 個のうち java、go、csharp、javascript、lua、php、perl、
  rust、cpp_stl、ruby、python が 615、nim が 219 (`valid: expr` が無い)。生成された code を動かしたのは Python、Ruby、Java だけ。
- 検査の `instance` を足しても、Kaitai の error の文は .bgn の error の文 (ADR 0074) と同じにはならない。

## 代替案

- 腕ごとに型を作り `switch-on` で選ぶ: 後ろの式が `body.as<..>.x` になり、型の違う腕を cpp が 1 つにまとめられない。
- 腕の field だけ `type: {switch-on: ..}` でまとめる: 腕の中の順番が違うと書けない。
- EBM から作る: 読み方が文になっていて、宣言に戻せない。
