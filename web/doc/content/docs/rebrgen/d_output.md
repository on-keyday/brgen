---
title: "D の出力を使う"
weight: 13
---

# D の出力 (ebm2d) を使う

`ebm2d` が書く D の code を、利用者の program から使うための約束をまとめる (設計は ADR 0082)。
LDC 1.43.0 (D の front end 2.113) で確かめている。dmd と gdc では確かめていない。外の package は要らない (標準 library の `std.traits` だけを使う)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2d -i frame.ebm -o frame.d
ldc2 main.d frame.d      # main.d が `import frame;` する
```

1 つの .bgn が 1 つの `.d` (1 つの module) になる。`module` の宣言は既定では書かない (file の名前が module の名前になる)。`--module-name NAME` で `module NAME;` を書く。
失敗の型 `BgnException` などの runtime は file の中に入っている。
複数の .bgn から作った file を 1 つの program に入れる時は、runtime を 1 つにする。1 つ目は普通に作り、他は `--runtime-module` でその module を指す
(runtime を書かず、`public import frame;` を書く)。こうすると `BgnException` が 1 つになり、どの file の失敗も `catch (BgnException e)` で受けられる。

```sh
ebm2d -i frame.ebm -o frame.d
ebm2d --runtime-module frame -i other.ebm -o other.d
```

生成した code は全部 `@safe`。format は `struct` (値) になる (`format Message` → `Message`)。名前は次のように変わる。

- 予約語、型の property (`init` `sizeof` `min` `max` など)、生成した code が使う名前 (`decode` `decodeNext` `decodeInto` `encode` `encodeTo` `main` など) と `bgn` `Bgn` で始まる名前は、後ろに `_` が付く (`body` → `body_`)。
- `__` で始まる名前 (D が予約する) は前に `x` が付く (`__x` → `x__x`)。
- 付けた後に他の名前と重なる時 (`encode` と `encode_` の両方がある時) は、生成の時に 2 つの名前と行を挙げた error になる (番号を付けて逃げない、ADR 0044)。
- enum の member は `Kind.text` のまま。
- ASCII でない名前は、D の識別子に使える文字ならそのまま使える。絵文字などは使えない (compile の error になる)。
- `bgn` `Bgn` で始まる型と関数 (`BgnReader`、`bgnKeep` など) は runtime の物 (中の物) で、変わりうる。`--runtime-module` で 2 つ目の file が使うので public だが、使うのは下の表の物と `bgnCopy` だけにする。`BgnReader` と `BgnWriter` を取る `decode` と `encode` は `private` (ADR 0079)。

## decode と encode

例の format:

<!-- d_bgn begin -->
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
<!-- d_bgn end -->

| 関数 | 返す物 |
|---|---|
| `Message()` | 既定の値の struct |
| `Message.decode(data, pos = 0)` | 値。`data` は `const(ubyte)[]`、`pos` は読み始める位置 |
| `Message.decodeNext(data, pos)` | 値。`pos` (`ref size_t`) を次の値が始まる位置に進める |
| `value.decodeInto(data, pos = 0)` | 今ある `value` へ読み、次の値が始まる位置 (`size_t`) を返す |
| `value.encode()` | `ubyte[]` |
| `value.encodeTo(buf)` | `buf` (`ref ubyte[]`) の後ろに書く |

- 失敗は例外 `BgnException` (下の「エラー」)。
- decode は `pos` から 1 つ読む。余りは誤りにしない。続けて読む時は `decodeNext` を使う (入力を切り分けて写さずに済む)。失敗した時、`pos` は変わらない。
- decode は入力を写して読み、返した値は入力と memory を共有しない (入力の buffer を後で書き換えても、値は変わらない)。
- `encode` と `encodeTo` は `const` で、`const` や `immutable` の値も書ける。生成した他の method (getter、setter、.bgn の `fn`) は `const` でない。
- 配列の長さの field (`length`) は、encode が入れ直さない。合わない時は `value` の失敗になる。setter (`value.set_body_([...])`) は長さも入れ、入らなければ `false` を返す。
- struct は値なので、`auto m = Message(kind: Kind.text, length: 5, body_: data);` で作り (名前付きの引数)、`m.length = 5;` で変える。

値の形:

| .bgn | D |
|---|---|
| 符号無し整数 | 入る幅の `ubyte` `ushort` `uint` `ulong` (u24 は `uint`)。encode の時に幅に入るかを調べる |
| 符号付き整数 | `byte` `short` `int` `long` |
| 浮動小数点 | f32 は `float`、f16 と f64 は `double`。f32 の signaling NaN の bit は読み書きで残る。既定の値は `0` (D の `.init` の NaN ではない) |
| 固定長の配列 `[4]u8` | `ubyte[4]` (値として struct の中に入る。要素の合計が 64 KiB を超える物は、生成の時に warning が出る。thread と fiber の stack を超えうるため。既定の `core.thread.Fiber` では 64 KiB で落ちた) |
| 長さの変わる配列 | `T[]` (GC の slice) |
| enum | `enum Kind : ubyte`。名前の無い値も持てる (`cast(Kind) 7`)。既定の値は `0` の値 (D の `.init` の最初の member ではない) |
| 条件の中の field | struct には、どの条件の組かを持つ field が 1 つ入る (名前は生成の都合の物)。読むのは getter (`m.field()`: 今の条件に無い field は `BgnOpt!T` の `has` が `false`、値は `value`)、入れるのは setter (`m.set_field(x)`、入らなければ `false`)。条件を決める field を先に入れる |
| 自分を含む format | `T*` (無い事は `null`) |

getter、setter、.bgn の `fn` は struct の method になる (`m.second()`)。これらの中の失敗も `BgnException`。

## エラー

`BgnException` は `Exception` の子で、次の field を持つ。

| field | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表) |
| `msg` | `"Message.body: input ends: 5 bytes needed, 1 left"` のような文。人が読む物で、版で変わりうる |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `offset` | 失敗した読みが始まる位置 (入力の先頭からの byte 数。`pos` を渡しても入力の先頭から)。値の検査 (`length == 4` など) の失敗と encode では `-1` |
| `needed` | `shortInput` の時、あと何 byte 要るか。分からない時は `0`。これより少なく足しても、その field は越えられない。足りても、次の field でまた足りなくなる事はある |

program で分けるのは `kind` (`BgnErrorKind`) でする (ADR 0074)。

| `kind` | 意味 |
|---|---|
| `BgnErrorKind.shortInput` | 入力が終わった。続きが届けば decode できるかもしれない |
| `BgnErrorKind.invalid` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `BgnErrorKind.value` | encode できない値 |
| `BgnErrorKind.shortOutput` | 書く先が足りない。D では出ない (書く先は伸びる。他の言語と揃えるための名前) |
| `BgnErrorKind.unsupported` | 生成した code ができない事 |

生成した code は、添字、長さ、0 割り、共用体の腕、変換の範囲を先に調べて `BgnException` を投げる。D の Error (`RangeError` など) と 0 割りの signal には頼らないので、`-release -boundscheck=off` でも同じ結果になる (unictest は既定と `-release -boundscheck=off` の両方で動かしている)。

## 続きを待つ (TCP の stream)

`shortInput` の時は、byte を捨てずに取っておき、届いた分を後ろに足して、もう一度 decode する。
この節の code は試験 `rebrgen/test/d_doc/run.py` で動かしている。

<!-- d_example begin -->
```d
module reader;

import frame;

struct Reader {
    private ubyte[] kept;    /// the bytes that are kept
    private size_t size = 1; /// how many of them the next decode needs

    enum maxSize = 1024 * 1024;

    /// Gives the messages that are complete; the rest is kept for the next call
    Message[] feed(const(ubyte)[] data) {
        Message[] result;
        kept ~= data;
        if (kept.length < size) {
            return result;
        }
        size_t pos = 0;
        while (true) {
            try {
                result ~= Message.decodeNext(kept, pos);
            }
            catch (BgnException e) {
                if (e.kind != BgnErrorKind.shortInput) {
                    throw e;
                }
                const need = kept.length - pos + (e.needed > 0 ? cast(size_t) e.needed : 1);
                if (need > maxSize) {
                    throw new Exception("a message is too long");
                }
                kept = kept[pos .. $].dup;
                size = need;
                return result;
            }
        }
    }
}
```
<!-- d_example end -->

- 上限を自分で決める。長さの field が大きい値の時も `shortInput` なので、上限が無いと、来ない byte を待って memory が増える。`needed` を足して比べるので、長すぎる message は届く前に断れる。
- 揃うまで decode を呼ばない (`size`)。届くたびに decode を呼ぶと、大きい field 1 つでも読み直しが続く。
- decode は毎回先頭から読み直す。**要素の多い配列は、届くたびに全部を読み直すので、時間が大きさの 2 乗になる**。その時は、個数の所までと要素とを別の format として decode し、読めた要素を自分で持つ。

## 値の写し

.bgn の代入 (`a = b`) は値の写しになる。D の struct の代入は field ごとの写しで、固定長の配列は写るが、slice (`T[]`) と pointer (`T*`) は共有になる。
生成した code は、共有になる所で runtime の `bgnCopy` (深い写し) を呼ぶ。
利用者が `=` で写した値は slice と pointer を共有する。片方の要素を書き換えると、もう片方も変わる。別にしたい時は `bgnCopy(value)` で深く写す。

```d
auto copied = bgnCopy(m);   // m.body_ と copied.body_ は別の memory
```

## できない事

次の形は、生成の時に error で断る。

- byte の境界に揃わない書き込み (`ebmgen` の message に `not part of a byte aligned group` と出る)。byte に揃う bit field の組は使える。
- `_` を付けた後に重なる名前 (上の「生成」)。

他に:

- `@nogc` と betterC は対象外 (失敗は GC の例外、配列は GC の slice)。C から使う時は ebm2c を使う。
- 入力を写さずに指す形 (ADR 0082 の `--borrow-input`) はまだ無い。
- `decode` と `decodeNext` は、失敗した時、それまでに読めた field を返さない。`decodeInto` は、失敗した時、`value` に失敗より前に読めた field が入っている (残りは前の値のまま)。
- 入力は byte の列 1 つ。stream から少しずつ読む口は無い (上の `feed` の形にする)。

## 利用者が直す事 (ADR 0079 より前の生成物から)

- `value.decode(reader)` と `value.encode(writer)` (`ref BgnReader` / `ref BgnWriter` を取る物) は `private` になり、別の module から呼べない。
  今ある値へ読むのは `value.decodeInto(data, pos)` (次の位置を返す)、書くのは `encode()` か `encodeTo(buf)`。
- `.bgn` の名前 `decodeInto` は、他の生成した名前と同じく `decodeInto_` になる。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v.value(state)` は `v.value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
