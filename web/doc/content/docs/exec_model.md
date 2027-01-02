---
title: "Exec Model"
weight: 1
# bookFlatSection: false
# bookToc: true
# bookHidden: false
# bookCollapseSection: false
# bookComments: false
# bookSearchExclude: false
---

# 実行モデル

TODO(on-keyday): 現実に即したものに変えよ

現時点での brgen の実行モデルを定義する。
このモデルは将来変更される可能性がある。
この実行モデルではバイナリデータの読み込み、書き込みの状態と言語の各構文との対応を示す。
なお実行モデルはあくまで抽象機械に対する操作を表しており、
それをどう実装するか(具体的な入出力インターフェイスやデータの保持方法等)は実装者次第である。

用語を定義する

- input - 入力のバイト列のこと
- output - 出力のバイト列のこと
- IO - input/output の両方のこと、その略
- stream - IO のうち終端が決定できないもの
- block - IO のうち終端が決定できるもの
- bit_stream - IO をビット単位で扱うもの。なお bit_stream と言っているが stream の場合も block の場合もありえる。
- offset - IO の現在の読み取り、書き取り位置(バイト単位)
- bit_offset - bit_stream の現在の読み取り位置、書き取り位置(ビット単位)。offset と組み合わせて使う
- 実行 - IO や offset,bit_offset などになんらかの操作を加えたり、データを取り出したりすること
- instance - input の場合、実行の結果生じたデータを保持するもの。output の場合、実行の元となるデータを保持するもの

## input/output

1 byte=8 bit を前提として実行モデルを定義する。
以下例示があるが、input や output 内の数値に意味はなく説明用である。
例えば以下のフォーマットの場合。

```
format A:
    a :u8
```

実行モデルは次のように変化する

input 実行前

```
input = [ 0x10, 0x20 ]
offset = 0
instance = {}
```

input 実行後

```
input = [ 0x10, 0x20 ]
offset = 1
instance = { a: 0x10 }
```

ここで offset が 0 から 1 に変化するが、input にはなんの変化ももたらさないことに留意したい。
他の方法としては以降確実に offset が後退することがないことが保証できるならば実行後を以下のようにもできる。

```
input = [ 0x20 ]
offset = 0
instance = { a: 0x10 }
```

この例では input からデータを取り出し input の先頭を削除することで進行を表現している。

output の場合はどうかというと

output 実行前

```
output = []
offset = 0
instance = { a: 0x10 }
```

output 実行後

```
output = [ 0x10 ]
offset = 1
instance = { a: 0x10 }
```

となる。

## endian

続いて次のようなフォーマットを考える。

```
format B:
    b :u16
```

brgen では元々の開発動機がネットワークプロトコルフォーマット向けのものであるため、
既定ではビッグエンディアンとすることにしている。なお、明示的にエンディアンを指定していない場合はビッグエンディアンがデフォルトだが、
ジェネレーターはその動作をコマンドラインオプション等で変更できるようにしても良い。
この既定の動作の実行モデルは以下である。

input 実行前

```
input = [ 0x12 , 0x34 ]
offset = 0
instance = {}
```

input 実行後

```
input = [ 0x12 , 0x34 ]
offset = 2
instance = { b: 0x1234 }
```

output 実行前

```
output = []
offset = 0
instance = { b: 0x5678 }
```

input 実行後

```
input = [ 0x56 , 0x78 ]
offset = 2
instance = { b: 0x5678 }
```

なお例えば以下のようにするとリトルエンディアンとして明示的に指定できる。

```
format B:
    b :ul16
```

この場合の実行モデルは以下である。

input 実行前

```
input = [ 0x12 , 0x34 ]
offset = 0
instance = {}
```

input 実行後

```
input = [ 0x12 , 0x34 ]
offset = 2
instance = { b: 0x3412 }
```

output 実行前

```
output = []
offset = 0
instance = { b: 0x5678 }
```

output 実行後

```
input = [ 0x78 , 0x56 ]
offset = 2
instance = { b: 0x5678 }
```

なお、この明示的にエンディアンを指定する構文で書かれたものはコマンドラインオプション等で変更するべきではない。

## 複数のフィールド

以上のモデルを複数フィールドの場合に適用する。

```
format C:
    c1 :u8
    c2 :u32
    c3 :u16
    c4 :u16
```

input

```
input = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09 ]
offset = 0
instance = {}
```

```
input = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09 ]
offset = 9
instance = { c1: 0x01, c2: 0x02030405, c3: 0x0607, c4: 0x0809 }
```

output

```
output = []
offset = 0
instance = { c1: 0x01, c2: 0x03040506, c3: 0x0708, c4: 0x090A }
```

```
output = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09]
offset = 9
instance = { c1: 0x01, c2: 0x02030405, c3: 0x0607, c4: 0x0809 }
```

なおリトルエンディアンの場合は以下。

input

```
input = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09 ]
offset = 0
instance = {}
```

```
input = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09 ]
offset = 9
instance = { c1: 0x01, c2: 0x05040302, c3: 0x0706, c4: 0x0908 }
```

output

```
output = []
offset = 0
instance = { c1: 0x01, c2: 0x02030405, c3: 0x0607, c4: 0x0809 }
```

```
output = [ 0x01, 0x05, 0x04, 0x03, 0x02, 0x07, 0x06, 0x09, 0x08 ]
offset = 9
instance = { c1: 0x01, c2: 0x02030405, c3: 0x0607, c4: 0x0809 }
```

## 配列

brgen は 2 種類の配列を定義している。静的配列と動的配列である。
まず静的配列の例を見せる。

```
format D:
    d :[4]u16
```

このように定数を指定すると静的配列になる。なお、定数は定義のパース時に値を決定できる場合であり、例えば以下の場合も静的配列として使うことが可能である。

```
N ::= 1 + 2 + 3 - 2
format D:
    d :[N]u16
```

このとき、N は定数かつその定義は `1+2+3-4` でパース時に決定可能であるため、N は 4 に置き換えられ、要素数 4 の静的配列として扱われる。
なお、定数として扱える範囲は brgen のパース時の計算能力の向上(対応している演算等の増加)によって範囲が広がる予定である。

なおこのときの実行モデルは以下のようになる。

input

```
input = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 ]
offset = 0
instance = {}
```

```
input = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 ]
offset = 8
instance = { d: [ 0x0102, 0x0304, 0x0506, 0x0708 ] }
```

output

```
output = []
offset = 0
instance = { d: [ 0x0102, 0x0304, 0x0506, 0x0708 ]  }
```

```
output = [ 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 ]
offset = 8
instance = { d: [ 0x0102, 0x0304, 0x0506, 0x0708 ]  }
```

TODO(on-keyday): 続きを書く

# ビットフィールド

本言語ではビットフィールドが特別扱いされないという事になっている。
まあ筆者も他の類似ツールが`bitfield(16) { n :1, reserved :15 }`みたいな書き方しているのや capnproto とかいうフォーマットのやつがこの言語の書き方では
うまく表せないなあと気づいたとき変えるべきかと思ったりはしているが、
現状こんな感じである。

```
format E:
    a :u2
    b :u2
    d :u4
```

なにも指定しないデフォルトの状態ではこれらは上位ビットから割り付けられて行く
マスク値で言うと a が 0xC0,b が 0x30,c が 0x0f である。

なおこの割り付け順序は以下のようにすると lsb からになる。

```
format F:
    input.bit_order = config.bit_order.lsb
    a :u2
    b :u2
    d :u4
```

この場合は a が 0x03,b が 0x0C,c が 0xf0 である。

rebrgen のジェネレーターがビットフィールドに setter を出す場合 (C、Go、Rust、LLVM)、field の幅に入らない値 (u2 なら 4 以上、i2 なら -2〜1 の外) を渡すと setter は失敗を返し、値は変えない。

rebrgen のジェネレーターの encode は、整数と enum の field (配列の要素を含む) の値がその field の幅に入らない時に失敗する。ビットフィールドに限らず、u24 なら 0〜16777215 の外、i16 なら -32768〜32767 の外である。enum は基底の型の幅だけを見るので、幅に入るがどの member でもない値はそのまま書く。言語の型がその幅をちょうど表す時 (C の u8 を uint8_t で持つ時など) は、範囲外の値をそもそも持てないので検査しない。

f32 と f16 の field も同じで、有限の値が field の幅では無限大になる時 (f32 は 2^128 - 2^103 以上、f16 は 65520 以上。負の側も同じ) に失敗する。無限大と NaN は書ける。値の丸めは失敗ではない。言語が f32 の型で持つ field は、範囲外の値を持てないので検査しない。

この検査は速さのために外せる。`.bgn` に `config.<lang>.no_encode_range_check = true` (例: `config.python.no_encode_range_check = true`) と書くか、ジェネレーターに `--no-encode-range-check` を渡す。両方ある時は `.bgn` の方が先で、どちらも無ければ検査する。外した時、幅に入らない値は失敗にならない。多くの言語 (Ruby、TypeScript、Java、Scala、C#、C++) では上位の bit が消えた値が書かれ、Python の 1 byte の field (`u8` や `u8` の enum) では言語の側の `ValueError` になる。Lua と PHP では、値を書く関数 (Lua の `string.pack` と実行時の関数、PHP の実行時の関数) が幅に入らない値を拒む (例: `8 does not fit in u3`)。ビットフィールドでは、値は field の幅に切られて書かれるか、Lua や PHP の bit だけの format のように、書かれずに失敗する。どちらの場合も、隣の field の bit は変わらない。外せるのは値の範囲の検査だけで、配列や長さの検査など壊れた入力から守る検査と、ビットフィールドの setter の検査はそのまま残る。

# 先読みの値の検査

`next :u8(input.peek = true)` の encode は、next を書かず、次に書くフィールドの値が next と同じかを調べ、違えば失敗する([ビルトイン](./builtin.md))。

この検査は速さのために外せる。`.bgn` に `config.<lang>.no_peek_check = true` (例: `config.python.no_peek_check = true`) と書くか、ジェネレーターに `--no-peek-check` を渡す。両方ある時は `.bgn` の方が先で、どちらも無ければ検査する。

外した時は、encode したバイト列を decode すると元のオブジェクトに戻ることが保証されない。next の値は捨てられ、次のフィールドの値がそのまま書かれる。`if next == 1:` のように next で何を書くかを決めている時は、next の値で選んだ物が書かれるので、そのバイト列を読むと別の分岐になったり、decode が失敗したりする。next が正しい値なら、外しても外さなくても、書かれるバイト列は同じである。外れるのはこの検査だけで、decode の動きは変わらない。

# 枝の中のフィールドを読む前の検査

`if` や `match` の中のフィールドを encode が読む時 (assert、長さの式、自分で書いた `fn encode`)、ジェネレーターの encode は、条件が選ぶ枝をオブジェクトが本当に持っているかを先に調べ、違えば失敗する。decode した後で条件のフィールドだけを変えたオブジェクトがこれに当たる。

この検査は速さのために外せる。`.bgn` に `config.<lang>.no_union_read_check = true` (例: `config.cpp.no_union_read_check = true`) と書くか、ジェネレーターに `--no-union-read-check` を渡す。両方ある時は `.bgn` の方が先で、どちらも無ければ検査する。

外した時、そのようなオブジェクトの encode がどうなるかは保証されない。C と C++ は null pointer を読むことがあり (未定義の動作)、Go、Rust、Zig は panic し、ほかの言語ではその言語のエラーになるか、値が無いまま計算が進む。枝を書く時の検査は外れないので、枝と条件が合っているオブジェクトなら、外しても外さなくても書かれるバイト列は同じである。

# 終わりの印と文字列のフィールドの検査

文字列で終わる配列 (`text :[..]u8` の次に `:"\0"`) の中にその文字列が有ると、decode は途中で止まる。ジェネレーターの encode は、そのような値なら失敗する。また、名前のある文字列のフィールド (`magic :"PNG"`) の値が `.bgn` の文字列と違う時も失敗する。ただし全部 0 の値はエラーにならず、`.bgn` の文字列が書かれる。文字列のフィールドはどの言語でも 0 の並びで始まるので、これを「まだ入れていない」とみなす。数のフィールド (`magic :u8(3)`) には初期値を持つ言語が多く、0 は普通の値でもあるので、0 でも違う値ならエラーになる。

2 つの検査は速さのために 1 つずつ外せる。`.bgn` に `config.<lang>.no_terminator_check = true`、`config.<lang>.no_literal_check = true` と書くか、ジェネレーターに `--no-terminator-check`、`--no-literal-check` を渡す。両方ある時は `.bgn` の方が先で、どちらも無ければ検査する。

配列の検査を外した時は、encode したバイト列を decode すると元のオブジェクトに戻ることが保証されない。配列は途中で終わり、残りのバイトは次のフィールドとして読まれる。利用者の入力をそのまま配列に入れる時は外さない方が良い。文字列の検査を外した時は、フィールドに入れた値は捨てられ、いつも `.bgn` の文字列が書かれる。

配列の要素がバイトでない時は、decode と同じく、要素の始まる所だけで比べる。要素の最初のバイトが `.bgn` から分からない時 (要素が自分の `fn encode` を持つ時など) は、ebmgen が警告を出し、その配列の中に印が有っても encode は気付かない。nast のジェネレーター (`nast2go`、`nast2ts`) は書いた後のバイトを見るので、この場合も気付く。

# 項目が入力のどこにあるか (`--trace`)

ジェネレーターに `--trace` を付けると、デコードが、読んだフィールドと配列の要素の入力の中の位置を、呼ぶ側が渡した object に知らせる。今は TypeScript (`ebm2ts`) だけにあり、他のジェネレーターは `--trace` を断る。付けない時の生成コードは変わらない。生成したファイルの `DecodeTrace` を実装した object を `T_decode({ view, offset: 0, trace })` のように渡すと、フォーマットの始めと終わりに `enter` と `leave`、フィールドと要素の始めと終わりに `begin` と `end` が呼ばれる。位置は byte と、その byte の中で既に読んだ bit の数で、`input.subrange` の中でも入力の先頭から数える。`end` には読んだ値が渡る。名前の無いフィールドの名前は `""` になる。デコードが失敗した時は、読んでいる途中だった物の `end` と `leave` は呼ばれないので、残った `begin` の列が失敗した場所を表す。`trace` を渡さない時は何も呼ばないが、フィールドごとに有無を見る分だけ遅くなる。
