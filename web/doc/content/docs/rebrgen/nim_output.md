---
title: "Nim の出力を使う"
weight: 12
---

# Nim の出力 (ebm2nim) を使う

`ebm2nim` が書く Nim の code を、利用者の program から使うための約束をまとめる (設計は ADR 0081)。
Nim 2.4.4 で確かめている。外の package は要らない (標準 library だけ)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2nim -i frame.ebm -o frame.nim
nim c main.nim      # main.nim が `import frame` する
```

1 つの .bgn が 1 つの `.nim` (1 つの module) になる。失敗の型 `BgnError` などの runtime は file の中に入っている。
複数の .bgn から作った file を 1 つの program に入れる時は、runtime を 1 つにする。1 つ目は普通に作り、他は `--runtime-module` でその module を指す
(runtime を書かず、`import frame` と `export frame` を書く)。こうすると `BgnError` が 1 つになり、どの file の失敗も `except BgnError` で受けられる。

```sh
ebm2nim -i frame.ebm -o frame.nim
ebm2nim --runtime-module frame -i other.ebm -o other.nim
```

format は `object` になる (`format Message` → `Message`)。名前は次のように変わる。

- Nim の名前は頭の 1 文字の後の大文字小文字と `_` を区別しない (`payloadLength` = `payload_length`)。この比べ方で重なる名前が 1 つの format や file にあると、生成の時に 2 つの名前と行を挙げた error になる (番号を付けて逃げない、ADR 0044)。
- enum の member は `<Enum>_<member>` の定数になる (`Kind.text` → `Kind_text`)。
- 予約語は `` ` `` で囲む。`result`、`self`、`Option` のように生成した code が使う名前と、`bgn` で始まる名前は後ろに `X` が付く。頭や末尾の `_` と `__` は Nim で書けないので `x_a`、`a_x`、`a_b` になる。
- `bgn` で始まる型と proc (`BgnReader`、`bgnKeep` など) は runtime の物 (中の物) で、変わりうる。`--runtime-module` で 2 つ目の file が使うので export してあるが、使うのは下の表の物だけにする。`BgnReader` と `BgnWriter` を取る `decode` と `encode` は export しない (ADR 0079)。

## decode と encode

例の format:

<!-- nim_bgn begin -->
```
input.endian = config.endian.big

enum Kind:
    :u8
    text = 1
    number = 2

format Message:
    kind :Kind
    length :u16
    body :[length]u8
    kind != Kind.number || length == 4
```
<!-- nim_bgn end -->

| proc | 返す物 |
|---|---|
| `Message()` | 既定の値の object |
| `Message.decode(data, pos = 0)` | `(value, 次の位置)`。`data` は `openArray[byte]` か `string`、`pos` は読み始める位置 |
| `value.decodeInto(data, pos = 0)` | 今ある `value` (`var`) へ読み、次の位置 (`int`) を返す |
| `value.encode()` | `seq[byte]` |
| `value.encodeTo(buf)` | `buf: var seq[byte]` の後ろに書く |

- 失敗は例外 `BgnError` (下の「エラー」)。
- decode は `pos` から 1 つ読む。余りは誤りにせず、次の位置を返す。続けて読む時は、その位置を次の `pos` に渡す (入力を切り分けて写さずに済む)。decode は入力を写さずに読み、返した値は入力と memory を共有しない。
- 配列の長さの field (`length`) は、encode が入れ直さない。合わない時は `bekValue` の失敗になる。setter (`value.set_body(@[...])`) は長さも入れ、入らなければ `false` を返す。
- object は値なので、`var m = Message(kind: Kind_text, length: 5, body: @[...])` で作り、`m.length = 5` で変える。

値の形:

| .bgn | Nim |
|---|---|
| 符号無し整数 | 入る幅の `uint8` `uint16` `uint32` `uint64` (u24 は `uint32`)。encode の時に幅に入るかを調べる |
| 符号付き整数 | `int8` `int16` `int32` `int64` |
| 浮動小数点 | f32 は `float32`、f16 と f64 は `float64`。f32 の signaling NaN の bit は読み書きで残る |
| 固定長の配列 `[4]u8` | `array[4, uint8]` (値として object の中に入る。要素の合計が 64 KiB を超える物は、生成の時に warning が出る。thread の stack を超えうるため) |
| 長さの変わる配列 | `seq[T]` |
| enum | `distinct` の整数型 (`Kind`)。member は定数 `Kind_text`。名前の無い値も持てる (`Kind(7)`)。`==` と `$` がある |
| 条件の中の field | object には、どの条件の組かを持つ field が 1 つ入る (名前は生成の都合の物)。読むのは getter (`m.field`、今の条件に無い field は `Option[T]` の none か `BgnError`)、入れるのは setter (`m.set_field(x)`、入らなければ `false`)。条件を決める field を先に入れる |
| 自分を含む format | `ref T` (無い事は `nil`) |

getter、setter、.bgn の `fn` は、format の値を最初の引数に取る proc になる (`m.second()`)。これらの中の失敗も `BgnError`。

## エラー

`BgnError` は `CatchableError` の子で、次の field を持つ。

| field | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表) |
| `msg` | `"Message.body: input ends: 5 bytes needed, 1 left"` のような文。人が読む物で、版で変わりうる |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `offset` | 失敗した読みが始まる位置 (入力の先頭からの byte 数。`pos` を渡しても入力の先頭から)。値の検査 (`length == 4` など) の失敗と encode では `-1` |
| `needed` | `bekShortInput` の時、あと何 byte 要るか。分からない時は `0`。これより少なく足しても、その field は越えられない。足りても、次の field でまた足りなくなる事はある |

program で分けるのは `kind` でする (ADR 0074)。

| `kind` | 意味 |
|---|---|
| `bekShortInput` | 入力が終わった。続きが届けば decode できるかもしれない |
| `bekInvalid` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `bekValue` | encode できない値 |
| `bekShortOutput` | 書く先が足りない。Nim では出ない (`seq` は伸びる。他の言語と揃えるための名前) |
| `bekUnsupported` | 生成した code ができない事 |

生成した code は、添字、長さ、0 割り、共用体の腕、変換の範囲を先に調べて `BgnError` を投げる。Nim の Defect (`IndexDefect` など) には頼らないので、`-d:release` でも `-d:danger` でも同じ結果になる (unictest は既定と `-d:danger` の両方で動かしている)。

## 続きを待つ (TCP の stream)

`bekShortInput` の時は、byte を捨てずに取っておき、届いた分を後ろに足して、もう一度 decode する。
この節の code は試験 `rebrgen/test/nim_doc/run.py` で動かしている。

<!-- nim_example begin -->
```nim
import frame

type Reader* = object
  kept: seq[byte]  ## the bytes that are kept
  size: int        ## how many of them the next decode needs

const maxSize = 1024 * 1024

proc initReader*(): Reader = Reader(size: 1)

## Gives the messages that are complete; the rest is kept for the next call
proc feed*(r: var Reader, data: openArray[byte]): seq[Message] =
  r.kept.add(data)
  if r.kept.len < r.size:
    return
  var pos = 0
  while true:
    try:
      let (message, next) = Message.decode(r.kept, pos)
      result.add(message)
      pos = next
    except BgnError as e:
      if e.kind != bekShortInput:
        raise
      let size = r.kept.len - pos + max(int(e.needed), 1)
      if size > maxSize:
        raise newException(ValueError, "a message is too long")
      r.kept = r.kept[pos .. ^1]
      r.size = size
      return
```
<!-- nim_example end -->

- 上限を自分で決める。長さの field が大きい値の時も `bekShortInput` なので、上限が無いと、来ない byte を待って memory が増える。`needed` を足して比べるので、長すぎる message は届く前に断れる。
- 揃うまで decode を呼ばない (`size`)。届くたびに decode を呼ぶと、大きい field 1 つでも読み直しが続く。
- decode は毎回先頭から読み直す。**要素の多い配列は、届くたびに全部を読み直すので、時間が大きさの 2 乗になる**。その時は、個数の所までと要素とを別の format として decode し、読めた要素を自分で持つ。

## 値の写し

.bgn の代入 (`a = b`) は値の写しになる。Nim の `object`、`array`、`seq` の代入は写しなので、生成した code もそのまま `=` を使う。
自分を含む format だけは `ref` なので共有になり、生成した code は写す所で `bgnCopy` を呼ぶ。
利用者が自分を含む format の値を `=` で写すと、`ref` の先は共有される。別にしたい時は `bgnCopy(value)` で深く写す。

## できない事

次の形は、生成の時に error で断る。

- byte の境界に揃わない書き込み (`ebmgen` の message に `not part of a byte aligned group` と出る)。byte に揃う bit field の組は使える。
- Nim の比べ方で重なる名前 (上の「生成」)。

他に:

- `decode` は、失敗した時、それまでに読めた field を返さない。`decodeInto` は、失敗した時、`value` に失敗より前に読めた field が入っている (残りは前の値のまま)。
- 入力は byte の列 1 つ。`Stream` から少しずつ読む口は無い (上の `feed` の形にする)。
- JS backend (`nim js`) は対象外。

## 利用者が直す事 (ADR 0079 より前の生成物から)

- `value.decode(reader)` と `value.encode(writer)` (`var BgnReader` / `var BgnWriter` を取る物) は export されなくなった。
  `var r = bgnReader(data, pos); value.decode(r); next = r.pos` は `next = value.decodeInto(data, pos)` に、書く方は `encode()` か `encodeTo(buf)` にする。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v.value(state)` は `v.value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
