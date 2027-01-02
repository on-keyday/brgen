---
title: "Elixir の出力を使う"
weight: 10
---

# Elixir の出力 (ebm2elixir) を使う

`ebm2elixir` が書く Elixir の code を、利用者の program から使うための約束をまとめる。Elixir 1.20 / OTP 28 で確かめている。
外の package は要らない。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2elixir -i frame.ebm --module-name=MyApp.Frame -o lib/my_app/frame.ex
```

| option | 意味 |
|---|---|
| `--module-name=NAME` | file の全ての module を入れる module。無い時は `Bgn` と .bgn の file 名 (`dns.bgn` → `Bgn.Dns`)。複数の .bgn から作った file は、この名前が違えば 1 つの program に入れられる |
| `--copy-bytes` | byte 列の field を入力から写す (下の「入力の memory」) |

format は module と struct になる (`format Message` → `MyApp.Frame.Message`)。名前は次のように変わる。

- module は大文字で始まる。field、変数、関数は、大文字で始まる名前だけを小文字と `_` に直す (`PayloadLength` → `payload_length`、`nextHeader` はそのまま)。
- 予約語や、ぶつかる名前には印が付く。module の名前の ASCII でない文字は `u1f385` のように書く。

## decode と encode

例の format:

<!-- elixir_bgn begin -->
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
<!-- elixir_bgn end -->

| 関数 | 返す物 |
|---|---|
| `Message.new()` | 既定の値の struct |
| `Message.decode(binary)` | `{:ok, struct, 残りの byte}` か `{:error, error}` |
| `Message.encode(struct)` | `{:ok, binary}` か `{:error, error}` |
| `Message.encode_to_iodata(struct)` | `encode` と同じで、結果が iodata |

- decode は入力の先頭から 1 つ読む。余りは誤りにせず、3 つ目に返す。余りを許さない時は `{:ok, value, ""}` で受ける。
- `encode_to_iodata` の結果は `:gen_tcp.send/2` や `File.write/2` にそのまま渡せる。大きい byte 列の field を写さない。
- 配列の長さの field (`length`) は、encode が入れ直さない。合わない時は `:value` の error になる。

値の形:

| .bgn | Elixir |
|---|---|
| 整数 | integer。encode の時に範囲を調べる |
| `u1` を含む整数の bit field | integer |
| 浮動小数点 | float。無限と NaN は `:infinity`、`:neg_infinity`、`{:nan, bits}` |
| `[n]u8`、`[..]u8` | binary |
| 他の配列 | list |
| enum | 名前の atom (`:text`)。名前の無い値は integer のまま |
| 条件の中の field | struct には `union` の 1 つの field。読むのは `Message.field(value)` (今の条件に無ければ `nil`)、入れるのは `Message.set_field(value, x)` (条件を決める field を先に入れる) |

## エラー

`error` は `<module>.Error` の struct (上の例では `MyApp.Frame.Error`)。例外でもあるので、`raise error` や `Exception.message(error)` もできる。

| field | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表) |
| `message` | `"Message.body: input ends: 5 bytes needed, 1 left"` のような文。人が読む物で、版で変わりうる |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事もある |
| `offset` | 失敗した読みが始まる位置 (入力の先頭からの byte 数)。値の検査 (`length == 4` など) の失敗と encode では `nil` |
| `needed` | `:short_input` の時、あと何 byte 要るか。これより少なく足しても、その field は越えられない。足りても、次の field でまた足りなくなる事はある |

分からない時、`path`、`offset`、`needed` は `nil`。入力の終わりまでの配列 (`[..]u8`) の後に field がある format は、入力の終わりで区切るので、続きの届く stream には向かない (足りない時の `offset` は配列の始まり)。program で分けるのは `kind` でする (ADR 0074):

| `kind` | 意味 |
|---|---|
| `:short_input` | 入力が終わった。続きが届けば decode できるかもしれない |
| `:invalid` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ。`input.subrange(n, offset)` と `input.subrange(.., offset)` は入力全体から読むので、入力の終わりで足りなければ、範囲の中でも `:short_input` |
| `:value` | encode できない値 |
| `:short_output` | 書く先が足りない。Elixir では出ない (他の言語と揃えるための名前) |
| `:unsupported` | 生成した code ができない事 |

`decode` と `encode` は値で返す。getter、`set_`、.bgn の `fn` を直接呼んだ時の失敗は、同じ struct の例外になる。

値を作る時は `Message.new()` から始める。`%Message{}` と書くと、中の struct の field は `nil` になる (module どうしが compile の時に待ち合わないため)。
`nil` のまま `encode` すると `:value` の error になり、`path` がその field を指す (`"Message.header: the value is not set"`)。`set_` と `fn` は同じ内容の例外、getter は `nil`。

## 続きを待つ (TCP の stream)

`:short_input` の時は、byte を捨てずに取っておき、届いた分を後ろに足して、もう一度 decode する。
この節の code は試験 `rebrgen/test/elixir_doc/run.py` で動かしている。

<!-- elixir_example begin -->
```elixir
defmodule MyApp.Reader do
  alias MyApp.Frame.Message

  @max 1024 * 1024

  # The bytes that are kept, and how many of them the next decode needs
  def new, do: {"", 1}

  # Gives the messages that are complete, and what to keep for the next call
  def feed({kept, size}, data) do
    bytes = kept <> data
    if byte_size(bytes) < size, do: {:ok, [], {bytes, size}}, else: messages(bytes, [])
  end

  defp messages(bytes, done) do
    case Message.decode(bytes) do
      {:ok, message, rest} ->
        messages(rest, [message | done])

      {:error, %{kind: :short_input} = error} ->
        size = byte_size(bytes) + (error.needed || 1)
        if size <= @max, do: {:ok, Enum.reverse(done), {bytes, size}}, else: {:error, "a message is too long"}

      {:error, error} ->
        {:error, error.message}
    end
  end
end
```
<!-- elixir_example end -->

GenServer では、`Reader.new()` を state に持ち、`{:tcp, socket, data}` ごとに `feed/2` を呼ぶ。

- 上限を自分で決める。長さの field が大きい値の時も `:short_input` なので、上限が無いと、来ない byte を待って memory が増える。`needed` を足して比べるので、長すぎる message は届く前に断れる。
- 揃うまで decode を呼ばない (`size`)。decode に渡した binary に byte を足すと、VM は全体を写し直す。届くたびに decode を呼ぶと、大きい field 1 つでも時間が大きさの 2 乗になる (4 MB を 1 KiB ずつで 800 ms。上の形なら 2 ms 以下)。
- decode は毎回先頭から読み直す。長さが先に分かる format では、足りない事がすぐに分かるので安い。**要素の多い配列は、届くたびに全部を読み直すので、時間が大きさの 2 乗になる**。その時は、個数の所までと要素とを別の format として decode し、読めた要素を自分で持つ。例: `rebrgen/sample_app/respd/lib/respd/stream.ex`。

## 入力の memory

byte 列の field は入力の binary の一部を指す (写さない)。そのため、64 byte より長い field を 1 つ持つだけで、入力の全体が memory に残る (64 byte 以下は VM が写す)。
64 KiB の packet から 65 byte の field を 1000 個残すと、約 64 MB になる。長く持つ値は、次のどちらかで切り離す。

- 残す所で `:binary.copy(value)` を呼ぶ。
- `--copy-bytes` を付けて生成する。全ての byte 列の field を decode の時に写す。

## できない事

次の形は、生成の時に error で断る。

- byte の境界に揃わない読み書き (`ebmgen` の message に `not part of a byte aligned group` と出る)。byte に揃う bit field の組は使える。
- 分岐の中の struct が自分の `fn encode` / `fn decode` を持つ形、byte 列と他の配列の間の cast、`&&` や `||` の右側の中で変数を書き換える形、`input.subrange` の中から外へ抜ける `return` / `break`、大きさの決まった配列の一部だけの読み書き。

他に:

- decode の途中の状態は取り出せない。失敗した時、それまでに読めた field は返らない。
- 入力は binary 1 つ。file や socket から少しずつ読む口は無い (上の `feed/2` の形にする)。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`Mod.value(v, state)` は `Mod.value(v)`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
