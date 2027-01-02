---
title: "Python と Ruby の出力を使う"
weight: 18
---

# Python (ebm2python) と Ruby (ebm2ruby) の出力を使う

生成した code の失敗の扱いをまとめる (ADR 0074)。

## Python

```python
import io, message

stream = io.BytesIO(data)
m = message.Message()
try:
    m.decode(stream)
except message.BgnShortInput as e:   # EOFError でもある
    wait_for(e.needed)               # これより少ない byte を足しても、この field は読めない
except message.BgnError as e:        # Exception でもある
    print(e.kind, e.path, e.offset, e)
```

`BgnError` は生成した file ごとにある。複数の file の失敗をまとめて受けるなら、`EOFError` と `Exception` を使うか、それぞれの
`BgnError` を並べる。

## Ruby

```ruby
require_relative "message"

begin
  m = Message.new
  m.decode(stream)
rescue BgnShortInput => e   # EOFError でもある
  wait_for(e.needed)
rescue BgnError => e        # BgnFailure (RuntimeError でもある) と BgnShortInput の両方
  puts e.kind, e.path, e.message
end
```

型と enum の member の名前が ASCII でない文字で始まる時は、前に `V` が付く (`種類` → `V種類`)。Ruby の定数は大文字で始まる物だけで、
`É` のように Ruby が大文字と認める字にも付く (Unicode の表を持たないため)。

`BgnError` は module で、`BgnFailure` と `BgnShortInput` が include している。

`rescue RuntimeError` だけでは、入力が足りない失敗を受けられない。前は、`[..]` の配列の後の field が足りない時だけ
`RuntimeError` だった。今はそれも `BgnShortInput` (`EOFError`) である。

## 属性

| 名前 | 中身 |
|---|---|
| `kind` | 文字列。`"SHORT_INPUT"` (入力が足りない)、`"INVALID"` (入力の誤り。長さの決まった範囲の中で足りない時も)、`"VALUE"` (書けない値)、`"UNSUPPORTED"`、`"UNSPECIFIED"` |
| `path` | 失敗した field。`"Message.body"` の形で、名前は `.bgn` の物 |
| `offset` | decode に渡した stream の中の位置 (`tell` / `pos`)。分からない時と encode では `None` / `nil` |
| `needed` | `"SHORT_INPUT"` で不足している byte 数の下限。分からなければ 0 |

- `offset` は渡された stream の先頭から数える。**decode を始めた所からではない。**
- 読み取りの不足では、その読み取りの始まり。検査の失敗では、その時の stream の位置 (検査した field の後)。
- `subrange` と `input = data` の中の失敗も、渡した stream の位置で言う。`data` がこの stream から続けて読んだ物でない時と、
  stream に位置が無い時 (pipe など) は `None` / `nil`。
- 文は変わりうる。program は `kind` と class で分ける。
- stream (利用者の reader) が投げた例外は、そのまま出てくる。
- Python の property に値を代入して投げられる `ValueError` は、これとは別の物で、変わらない。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。Python の `v.value(state)` は、property の `v.value`。Ruby の `v.value(state)` は `v.value`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
