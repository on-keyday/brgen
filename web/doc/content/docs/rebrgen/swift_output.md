---
title: "Swift の出力を使う"
weight: 13
---

# Swift の出力 (ebm2swift) を使う

`ebm2swift` が書く Swift の code の、失敗の扱いをまとめる (ADR 0074)。Swift 6.4 で確かめている。
外の package は要らない (Foundation も要らない)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2swift -i frame.ebm -o Frame.swift
# 同じ module の 2 つ目からは、共有する BgnError を書かない
ebm2swift -i other.ebm --no-runtime -o Other.swift
```

format は `public final class` になり、`decode(_:at:)` と `encode()` を持つ。

```swift
let (value, next) = try Message.decode(bytes)          // next: 読み終えた位置
let (second, _) = try Message.decode(bytes, at: next)  // 続きから
let out = try value.encode()
```

入力も出力も `[UInt8]` で、自前の reader や writer の型は無い。中で使う関数は `fileprivate` なので、
module に見えるのは format の型と `BgnError` だけになる。中では、入力の残りを `ArraySlice<UInt8>` として持つ
(byte を写さず、添字が元の配列での位置になる。ADR 0079)。

## エラー

生成した code が投げるのは `BgnError` (struct、`Error` に従う) で、次の property を持つ。
利用者の reader や `.bgn` の fn の中で起きた、`BgnError` でない error は、型を変えずにそのまま出る。

| property | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表) |
| `message` | `"Message.body: input ends: 5 bytes needed, 1 left (at offset 3)"` のような文。人が読む物で、版で変わりうる。`description` も同じ |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `offset` | 失敗した読みが始まる位置 (入力の配列の先頭からの byte 数。`at:` を渡しても配列の先頭から。範囲の中でも、`input = data` の中でも)。値の検査の失敗では、その前の最後の読みの始まり。分からない時と encode では `-1` |
| `needed` | `.shortInput` の時、少なくともあと何 byte 要るか。分からない時は `0` |

program で分けるのは `kind` でする。

| `kind` | 意味 |
|---|---|
| `.shortInput` | 入力が終わった。続きが届けば decode できるかもしれない |
| `.invalid` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `.value` | encode できない値 (検査に合わない、bit に入らない、union が条件と別の case を持つ) |
| `.shortOutput` | 書く先が足りない。Swift では出ない (出力の配列は伸びる。他の言語と揃えるための名前) |
| `.unsupported` | 生成した code ができない事 |
| `.unspecified` | 分からない (`BgnError("...")` で作った物、添字の外れなど runtime の helper の失敗) |

```swift
do {
    let (m, _) = try Message.decode(buffer)
    handle(m)
} catch let e as BgnError where e.kind == .shortInput {
    // 続きを待つ。e.needed byte より少なく足しても、その field は越えられない
} catch let e as BgnError {
    print("bad message: \(e.kind) at \(e.offset): \(e)")
}
```

今までの `catch let e as BgnError` と `e.message`、`BgnError("...")` はそのまま使える。

## 利用者が直す事 (ADR 0079 より前の生成物から)

- `BgnReader`、`BgnWriter`、`Bgn` は無くなった。`decode([UInt8], at:)` と `encode()` を使う。次の位置は結果の `next`、失敗の位置は
  `BgnError.offset`。
- 前の版と今の版で作った file を同じ module に混ぜると compile できない。全部を作り直す。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`try v.value(state)` は、property の `v.value`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
