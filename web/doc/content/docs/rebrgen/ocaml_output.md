---
title: "OCaml の出力を使う"
weight: 11
---

# OCaml の出力 (ebm2ocaml) を使う

`ebm2ocaml` が書く OCaml の code を、利用者の program から使うための約束をまとめる (設計は ADR 0077)。
OCaml 5.5.2 で確かめている。使う標準 library の関数は 4.14 までに入った物なので、4.14 以降で動くはず (CI は 5.4)。
外の package は要らない (標準 library だけ)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2ocaml -i frame.ebm -o frame.ml
ocamlfind ocamlopt -c frame.ml      # dune なら library の modules に置くだけ
```

1 つの .bgn が 1 つの `.ml` になり、file 名がそのまま module 名になる (`frame.ml` → `Frame`)。
失敗の型などの runtime は、file ごとに `Frame.Bgn` として入っている。複数の .bgn から作った file を 1 つの program に入れてもぶつからない。

format は file の中の module になる (`format Message` → `Frame.Message`)。名前は次のように変わる。

- module と variant の constructor は大文字で始まる。値、field、関数は先頭の 1 文字だけを小文字にする (`PayloadLength` → `payloadLength`、enum の `QUERY` → `qUERY`)。
- OCaml の予約語には `_` が付く。ASCII でない文字は UTF-8 の byte ごとに `u` と 16 進で書く (`長さ` → `ue9u95ub7ue3u81u95`)。
- 生成 file の中の型は `Frame.Bgn_t` にもあり、関数は `message__decode` のような名前でもある。これらは変わりうるので、公開の module (`Frame.Message`) を使う。

## decode と encode

例の format:

<!-- ocaml_bgn begin -->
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
<!-- ocaml_bgn end -->

| 関数 | 返す物 |
|---|---|
| `Message.create ()` | 既定の値の record |
| `Message.decode ?pos data` | `Ok (value, 次の位置)` か `Error error`。`data` は `string`、`pos` は読み始める位置 (既定 0) |
| `Message.encode value` | `Ok string` か `Error error` |
| `Message.encode_to buffer value` | `Buffer.t` の後ろに書く。`Ok ()` か `Error error` |
| `Message.decode_exn`、`Message.encode_exn` | 同じで、失敗は例外 `Frame.Bgn.Failed error` |

- decode は `pos` から 1 つ読む。余りは誤りにせず、次の位置を返す。続けて読む時は、その位置を次の `~pos` に渡す (入力を切り分けて写さずに済む)。
- 配列の長さの field (`length`) は、encode が入れ直さない。合わない時は `` `Value `` の error になる。
- record は `mutable` なので、`{ (Message.create ()) with length = 5; ... }` でも、`v.Frame.Message.length <- 5` でも作れる。

値の形:

| .bgn | OCaml |
|---|---|
| 62 bit 以下の符号無し整数、63 bit 以下の符号付き整数 | `int`。encode の時に幅に入るかを調べる |
| u63、u64、i64 | `int64`。u64 は bit のまま持つ (2^63 以上は負の値に見える。比べる時は `Int64.unsigned_compare`) |
| 浮動小数点 | `float`。f32 と f16 の field も `float` で持ち、encode で一番近い値に丸める (範囲の外の有限の値は `` `Value ``)。f32 の signaling NaN は読み書きで quiet NaN になる |
| `[n]u8`、`[..]u8` | `bytes` (入力から写した物。入力の `string` とは memory を共有しない) |
| 他の配列 | `'a array` |
| enum | `int`。名前は enum の module の値 (`Frame.Kind.text`)。名前の無い値も持てる |
| 条件の中の field | record には、どの条件の組かを持つ variant の field が 1 つ入る (名前は生成の都合の物)。読むのは getter (`Message.field v`、今の条件に無ければ失敗か `option`)、入れるのは setter (`Message.set_field v x`、入らなければ `false`)。条件を決める field を先に入れる |
| 自分を含む format、`*T` | `option` |

公開の module には decode / encode の他に、getter、setter、.bgn の `fn` が同じ名前で入る。これらの中の失敗は例外 `Frame.Bgn.Failed` になる。

## エラー

`error` は `Frame.Bgn.error` の record。

| field | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表) |
| `message` | `"Message.body: input ends: 5 bytes needed, 1 left"` のような文。人が読む物で、版で変わりうる |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事もある |
| `offset` | 失敗した読みが始まる位置 (入力の先頭からの byte 数。`~pos` を渡しても入力の先頭から)。値の検査 (`length == 4` など) の失敗と encode では `-1` |
| `needed` | `` `Short_input `` の時、あと何 byte 要るか。分からない時は `0`。これより少なく足しても、その field は越えられない。足りても、次の field でまた足りなくなる事はある |

`Frame.Bgn.to_string error` は message に種類と offset を足した文を返す。program で分けるのは `kind` でする (ADR 0074)。
`kind` は polymorphic variant なので、別の .bgn から作った file の失敗とも同じ値で比べられる:

| `kind` | 意味 |
|---|---|
| `` `Short_input `` | 入力が終わった。続きが届けば decode できるかもしれない |
| `` `Invalid `` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `` `Value `` | encode できない値 |
| `` `Short_output `` | 書く先が足りない。OCaml では出ない (`Buffer.t` は伸びる。他の言語と揃えるための名前) |
| `` `Unsupported `` | 生成した code ができない事 |

公開の `decode` と `encode` からは、`Error` 以外の形で失敗は出ない。入力から来た長さで memory を取る前に残りの byte 数と比べるので、
`Invalid_argument`、`Out_of_memory`、`Division_by_zero` なども出ない (試験 `rebrgen/test/ocaml_errors/run.py` が乱数の入力で確かめている)。

## 続きを待つ (TCP の stream)

`` `Short_input `` の時は、byte を捨てずに取っておき、届いた分を後ろに足して、もう一度 decode する。
この節の code は試験 `rebrgen/test/ocaml_doc/run.py` で動かしている。

<!-- ocaml_example begin -->
```ocaml
(* The bytes that are kept, and how many of them the next decode needs *)
type t = { mutable kept : string; mutable size : int }

let max_size = 1024 * 1024

let create () = { kept = ""; size = 1 }

(* Gives the messages that are complete; the rest is kept for the next call *)
let feed (r : t) (data : string) : (Frame.Message.t list, string) result =
  let bytes = r.kept ^ data in
  let keep pos size done_ =
    r.kept <- String.sub bytes pos (String.length bytes - pos);
    r.size <- size;
    Ok (List.rev done_)
  in
  let rec messages pos done_ =
    match Frame.Message.decode ~pos bytes with
    | Ok (message, next) -> messages next (message :: done_)
    | Error ({ Frame.Bgn.kind = `Short_input; _ } as e) ->
        let size = String.length bytes - pos + max e.Frame.Bgn.needed 1 in
        if size <= max_size then keep pos size done_ else Error "a message is too long"
    | Error e -> Error e.Frame.Bgn.message
  in
  if String.length bytes < r.size then keep 0 r.size [] else messages 0 []
```
<!-- ocaml_example end -->

- 上限を自分で決める。長さの field が大きい値の時も `` `Short_input `` なので、上限が無いと、来ない byte を待って memory が増える。`needed` を足して比べるので、長すぎる message は届く前に断れる。
- 揃うまで decode を呼ばない (`size`)。届くたびに decode を呼ぶと、大きい field 1 つでも読み直しが続く。
- decode は毎回先頭から読み直す。**要素の多い配列は、届くたびに全部を読み直すので、時間が大きさの 2 乗になる**。その時は、個数の所までと要素とを別の format として decode し、読めた要素を自分で持つ。

## 値の写し

.bgn の代入 (`a = b`) は値の写しになる。record、`bytes`、`array` は OCaml では共有されるので、後でどちらかが変わりうる所だけ、生成 code が写す (`Bytes.copy` など、format は `Marshal` で深く写す)。
利用者が decode の結果の record を書き換えても、次の encode がその値を書くだけで、他の値には響かない (decode した `bytes` は入力と共有しない)。
ただし、利用者が同じ `bytes` や record を 2 つの field に入れた時は、OCaml の普通の値と同じく共有される。

## できない事

次の形は、生成の時に error で断る。

- byte の境界に揃わない書き込み (`ebmgen` の message に `not part of a byte aligned group` と出る)。byte に揃う bit field の組は使える。
- 引数を取る decode / encode (`fn decode(x)` のような format) の公開の口。

他に:

- decode の途中の状態は取り出せない。失敗した時、それまでに読めた field は返らない。
- 入力は `string` 1 つ。`in_channel` から少しずつ読む口は無い (上の `feed` の形にする)。
- `.mli` は出さない。公開の module が型を再び書く形が interface の役をする。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`format__value v state` は `format__value v`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
