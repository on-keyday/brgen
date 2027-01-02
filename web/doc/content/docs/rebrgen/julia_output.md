---
title: "Julia の出力を使う"
weight: 14
---

# Julia の出力 (ebm2julia) を使う

`ebm2julia` が書く Julia の code を、利用者の program から使うための約束をまとめる (設計は ADR 0085)。
Julia 1.13.6 で確かめている。外の package は要らない (Base と Core だけを使う)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2julia -i frame.ebm --module-name Frame -o frame.jl
julia main.jl      # main.jl が `include("frame.jl"); using .Frame: Message` する
```

1 つの .bgn が 1 つの `.jl` (1 つの `module`) になる。module の名前は `--module-name NAME` で決める。無い時は入力の file の名前の最初を大文字にした物 (`frame.ebm` → `Frame`)。
失敗の型 `BgnError` などの runtime は、module の中の `module BgnRuntime` に入っている。
複数の .bgn から作った file を 1 つの program に入れる時は、runtime を 1 つにする。1 つ目は普通に作り、他は `--runtime-module` でその module を指す
(runtime を書かず、`using ..Frame.BgnRuntime` を書く)。こうすると `BgnError` が 1 つになり、どの file の失敗も `e isa Frame.BgnError` で受けられる。

```sh
ebm2julia -i frame.ebm --module-name Frame -o frame.jl
ebm2julia --runtime-module ..Frame -i other.ebm --module-name Other -o other.jl
```

何も `export` しない。利用者は `Frame.decode(Frame.Message, data)` と書くか、使う名前を `using .Frame: Message` で選ぶ。
.bgn の名前が Base の関数と同じ時 (`length` など) に export すると、利用者の側で曖昧になるため。
生成した code の中では Base と Core の名前を必ず修飾している (`Base.length`、`Core.UInt8`) ので、format の名前が `String` や `Vector` でも、fn の名前が `length` でも壊れない。
大きい module は package にして precompile すると、読み込みが速い (10000 行の module で、include は 17 秒、precompile した物は 0.3 秒だった)。

名前は次のように変わる。

- 予約語 (`begin` `end` `function` `struct` `module` `type` など) と、生成した code が使う名前 (`decode` `encode` `self` `nothing` `eval` `include` `Base` `Core` など) と、`bgn` `Bgn` で始まる名前は、後ろに `_` が付く (`end` → `end_`)。
- 付けた後に他の名前と重なる時は、生成の時に 2 つの名前と行を挙げた error になる (番号を付けて逃げない、ADR 0044)。
- enum の member は `Kind_text` (型の名前と `_` と member の名前) の定数になる。
- ASCII でない名前は、そのまま使える (絵文字も Julia の識別子になる)。
- `bgn` `Bgn` で始まる型と関数 (`BgnReader`、`bgnkeep` など) は runtime の物 (中の物) で、変わりうる。使うのは下の表の物と `bgncopy` だけにする。`BgnReader` と `BgnWriter` を取る `decode` と `encode` の method も中の物 (Julia には隠す手段が無いので、文書でそう決める。ADR 0079)。

## decode と encode

例の format:

<!-- julia_bgn begin -->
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
<!-- julia_bgn end -->

| 関数 | 返す物 |
|---|---|
| `Message()` / `Message(kind = Kind_text, length = 5, body = b)` | 既定の値の struct / 名前付きの引数で作った struct |
| `decode(Message, data, pos = firstindex(data))` | `(値, 次の位置)`。`data` は `AbstractVector{UInt8}` (`Vector`、`view`、`codeunits(s)`)。`pos` は読み始める位置 |
| `decode!(value, data, pos = firstindex(data))` | 今ある `value` へ読み、次の位置を返す |
| `encode(value)` | `Vector{UInt8}` |
| `encode!(buf, value)` | `buf` (`Vector{UInt8}`) の後ろに書き、`buf` を返す |

- `pos` と次の位置は Julia の添字 (1 始まり)。`data[next:end]` が残り。続けて読む時は、返った位置を次の `pos` に渡す (入力を切り分けて写さずに済む)。
- 失敗は例外 `BgnError` (下の「エラー」)。余りは誤りにしない。
- decode は入力を写して読み、返した値は入力と memory を共有しない (入力の buffer を後で書き換えても、値は変わらない)。
- 配列の長さの field (`length`) は、encode が入れ直さない。合わない時は `value` の失敗になる。setter (`set_body!(m, [...])`) は長さも入れ、入らなければ `false` を返す。
- format は `mutable struct` で、`m.length = 5` で変える。

値の形:

| .bgn | Julia |
|---|---|
| 符号無し整数 | 入る幅の `UInt8` `UInt16` `UInt32` `UInt64` (u24 は `UInt32`)。encode の時に幅に入るかを調べる |
| 符号付き整数 | `Int8` `Int16` `Int32` `Int64` |
| 浮動小数点 | f16 は `Float16`、f32 は `Float32`、f64 は `Float64`。f32 の signaling NaN の bit は読み書きで残る |
| 配列 (固定長も) | `Vector{T}`。固定長の配列は既定で要素が入っていて (`[3]u8` は 0 が 3 つ)、長さは encode の時に調べる |
| enum | `struct Kind; value::UInt8; end` と member の定数 `Kind_text`。名前の無い値も持てる (`Kind(9)`)。`==`、`hash`、表示 (`Kind_text`、`Kind(9)`)、`Int(k)` と `Integer(k)` で数に戻す。既定の値は `Kind(0)` |
| 条件の中の field | struct には、どの条件の組かを持つ field が 1 つ入る (名前は生成の都合の物)。読むのは getter (`second(m)`: 今の条件に無い field は `nothing`)、入れるのは setter (`set_second!(m, x)`、入らなければ `false`)。条件を決める field を先に入れる |
| 自分を含む format | `Union{Nothing,Chain}` (無い事は `nothing`) |

getter、setter、.bgn の `fn` は module の関数で、format を最初の引数に取る (`second(m)`)。これらも export しないので、`Frame.second(m)` と書くか、`using .Frame: second` で選ぶ。これらの中の失敗も `BgnError`。

## 値の比べ方

生成した型には `==` と `hash` が field ごとに定義されている。decode した値と作った値は、中身が同じなら `==` で、`Dict` や `Set` の key にもなる。
(Julia の `mutable struct` の `==` は、定義しないと同じ物かどうか (`===`) になる。)
浮動小数点の field は Julia の `==` のとおりで、NaN を持つ値は自分とも等しくない。

## エラー

`BgnError` は `Exception` の子の struct で、次の field を持つ。

| field | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表) |
| `msg` | `"Message.body: input ends: 5 bytes needed, 1 left"` のような文。人が読む物で、版で変わりうる |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `offset` | 失敗した読みが始まる位置。入力の先頭からの byte 数 (0 始まり)。その byte は `data[firstindex(data) + offset]` (`Vector` なら `data[offset + 1]`)。`pos` を渡しても入力の先頭から数える。値の検査 (`length == 4` など) の失敗と encode では `-1` |
| `needed` | `shortInput` の時、あと何 byte 要るか。分からない時は `0`。これより少なく足しても、その field は越えられない。足りても、次の field でまた足りなくなる事はある |

`offset` だけ数え方が違う (他の言語と同じ数を出すため)。
program で分けるのは `kind` (`BgnErrorKind.T`) でする (ADR 0074)。

| `kind` | 意味 |
|---|---|
| `BgnErrorKind.shortInput` | 入力が終わった。続きが届けば decode できるかもしれない |
| `BgnErrorKind.invalid` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `BgnErrorKind.value` | encode できない値 |
| `BgnErrorKind.shortOutput` | 書く先が足りない。Julia では出ない (書く先は伸びる。他の言語と揃えるための名前) |
| `BgnErrorKind.unsupported` | 生成した code ができない事 |

生成した code は、添字、長さ、0 割り、共用体の腕、変換の範囲を先に調べて `BgnError` を投げる。Julia の `BoundsError`、`DivideError`、`InexactError` には頼らないので、`julia --check-bounds=no` でも同じ結果になる (unictest は既定と `--check-bounds=no` の両方で動かしている)。

## 続きを待つ (TCP の stream)

`shortInput` の時は、byte を捨てずに取っておき、届いた分を後ろに足して、もう一度 decode する。
この節の code は試験 `rebrgen/test/julia_doc/run.py` で動かしている。

<!-- julia_example begin -->
```julia
module Reader

using ..Frame: Frame, Message

const MAX_SIZE = 1024 * 1024

"the bytes that are kept, and how many of them the next decode needs"
Base.@kwdef mutable struct Stream
    kept::Vector{UInt8} = UInt8[]
    size::Int = 1
end

"the messages that are complete; the rest is kept for the next call"
function feed!(s::Stream, data::AbstractVector{UInt8})::Vector{Message}
    result = Message[]
    append!(s.kept, data)
    if length(s.kept) < s.size
        return result
    end
    pos = firstindex(s.kept)
    while true
        try
            m, pos = Frame.decode(Message, s.kept, pos)
            push!(result, m)
        catch e
            if !(e isa Frame.BgnError && e.kind == Frame.BgnErrorKind.shortInput)
                rethrow()
            end
            rest = lastindex(s.kept) - pos + 1
            need = rest + (e.needed > 0 ? e.needed : 1)
            if need > MAX_SIZE
                error("a message is too long")
            end
            s.kept = s.kept[pos:end]
            s.size = need
            return result
        end
    end
end

end
```
<!-- julia_example end -->

- 上限を自分で決める。長さの field が大きい値の時も `shortInput` なので、上限が無いと、来ない byte を待って memory が増える。`needed` を足して比べるので、長すぎる message は届く前に断れる。
- 揃うまで decode を呼ばない (`size`)。届くたびに decode を呼ぶと、大きい field 1 つでも読み直しが続く。
- decode は毎回先頭から読み直す。**要素の多い配列は、届くたびに全部を読み直すので、時間が大きさの 2 乗になる**。その時は、個数の所までと要素とを別の format として decode し、読めた要素を自分で持つ。

## 値の写し

.bgn の代入 (`a = b`) は値の写しになる。Julia の `=` は `mutable struct` と `Vector` を共有する。
生成した code は、共有になる所で runtime の `bgncopy` (深い写し) を呼ぶ。
利用者が `=` で写した値は共有になる。片方の field を書き換えると、もう片方も変わる。別にしたい時は `Frame.bgncopy(value)` で深く写す (`Base.deepcopy` でも良い)。

```julia
copied = Frame.bgncopy(m)   # m.body と copied.body は別の memory
```

## できない事

次の形は、生成の時に error で断る。

- byte の境界に揃わない書き込み (`ebmgen` の message に `not part of a byte aligned group` と出る)。byte に揃う bit field の組は使える。
- `_` を付けた後に重なる名前 (上の「生成」)。

他に:

- 入力を写さずに指す形はまだ無い (decode は読んだ byte を写す)。
- `decode` は、失敗した時、それまでに読めた field を返さない。`decode!` は、失敗した時、`value` に失敗より前に読めた field が入っている (残りは前の値のまま)。
- 入力は byte の列 1 つ。`IO` から少しずつ読む口は無い (上の `feed!` の形にする)。

## 利用者が直す事 (ADR 0079 より前の生成物から)

- 今ある値へ読むのに `r = bgnreader(data, pos); decode(value, r)` と書いていたら、`next = decode!(value, data, pos)` にする
  (`pos` と `next` は Julia の添字。`bgnreader` の位置は 0 始まりだった)。`BgnReader` と `BgnWriter` を取る method は、今は呼べるが中の物になった。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`value(v, state)` は `value(v)`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
