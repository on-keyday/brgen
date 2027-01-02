---
title: "Zig の出力を使う"
weight: 18
---

# Zig の出力 (ebm2zig) を使う

`ebm2zig` が書く Zig の code の、失敗の扱いをまとめる (ADR 0074)。Zig 0.15 で確かめている。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2zig -i frame.ebm -o frame.zig
```

format は struct になり、`decode(reader, allocator)` と `encode(writer)` を持つ。

```zig
var stream = std.io.fixedBufferStream(bytes);
var frame: Frame = .{};
try frame.decode(stream.reader(), allocator);
```

## エラー

Zig の error は名前だけで、道 (field の名前) や位置を持たない (ADR 0074 で決めた。名前は std の reader / writer の物を変えずに使う)。生成した code の error の名前と、ADR 0074 の種類の対応:

| error | 種類 | いつ |
|---|---|---|
| `error.EndOfStream` | short input | decode で入力が終わった (std の reader の物)。配列の後ろの field が入る分が無い時もこれ。続きが届けば decode できるかもしれない |
| `error.ValidationFailed` | decode では invalid、encode では value | decode: .bgn の検査、長さの決まった範囲 (`input.subrange(n)`) の中で足りない、範囲の offset が大きさにならない。encode: .bgn の検査、要素の数が長さと違う、union が条件と別の case を持つ、長さの決まった範囲に書いた byte 数がその長さと違う |
| `error.Unsupported` | unsupported | 生成した code がまだできない形 (`a subrange with an offset cannot be written yet` など) |
| `error.Unseekable` | unsupported | peek する format を、seek できない reader (pipe など) から decode した。`std.io.bufferedReader` を通す |
| `error.OutOfMemory` | (allocator の失敗) | decode の allocator が取れなかった |
| writer の error (`error.NoSpaceLeft` など) | short output | encode: writer が返した error をそのまま返す |

2027-01-02 まで: `error.LengthMismatch` (今は `error.ValidationFailed`)、まだ書けない形は `error.ValidationFailed` (今は `error.Unsupported`)、範囲に長さより多く書くと `error.NoSpaceLeft` (今は `error.ValidationFailed`)。

decode の `error.EndOfStream` は「続きがあれば進めるかもしれない」、`error.ValidationFailed` は「続きを足しても直らない」で、この 2 つで分けられる。

入力の値の `+` `-` `*` が型に入らない時と、shift の量が型の bit 数以上の時も、decode と encode は panic せず `error.ValidationFailed` を返す。
error を返せない関数 (.bgn の `fn`、getter、setter) の中の計算だけは検査しないので、Debug と ReleaseSafe では panic、ReleaseFast では未定義になりうる。

## 失敗しうる関数

.bgn の `fn` で、検査や `error(...)` で失敗しうるもの (ADR 0057) は `anyerror!T` を返し、呼ぶ側は `try` で受ける。
失敗は呼んだ decode / encode の失敗になり、error は `error.ValidationFailed`。失敗しない `fn` は今までどおり `T` を返す。

## setter

bit を詰めた field は Zig の `u4` などの型で持つので、入らない値は型で断られる (encode に「bit 数に入らない」は無い)。
条件で有る無しが決まる field (union の中) の setter (`set_ExtendedPayloadLength`) は `bool` を返し、条件が選ばない case や、
選ばれた case の型に入らない値 (`PayloadLength` が 126 の時の 70000) では `false` を返して何も変えない。この `false` に種類は無い。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v.value(&state)` は `v.value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
