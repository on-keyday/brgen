---
title: "Lua の出力を使う"
weight: 20
---

# Lua の出力 (ebm2lua) を使う

`ebm2lua` が書く Lua の code の、失敗の扱いをまとめる (ADR 0074)。Lua 5.3 以降で動く。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2lua -i frame.ebm > frame.lua
```

file は module の table を返す。format ごとに `decode(data, pos)` (data は string、pos は 1 から) と `encode()` を持つ。

```lua
local m = dofile("frame.lua")
local frame, next_pos = m.Frame.decode(bytes)
local out = frame:encode()
```

## エラー

decode と encode は失敗すると `error` を table で投げる。`pcall` で受ける。

| field | 中身 |
|---|---|
| `kind` | `"SHORT_INPUT"`、`"INVALID"`、`"VALUE"`、`"SHORT_OUTPUT"`、`"UNSUPPORTED"`、`"UNSPECIFIED"` |
| `path` | .bgn の名前 (`"DNSLabel.label"`)。分からなければ `""` |
| `what` | 何が起きたか (`"input ends: 5 bytes needed, 1 left"`、`"check failed: n <= 10"`) |
| `offset` | decode で、入力の始め (`decode` の data の 1 byte 目) からの位置。分からなければ `nil` |
| `needed` | short input の足りない byte 数。分からなければ 0 |

`tostring(e)` は他の言語と同じ `<path>: <what>` で、位置が分かれば ` (at offset N)` が続く。
table の metatable は module の中の `_bgn.Error` で、`getmetatable(e).__tostring` を持つ。

| kind | いつ |
|---|---|
| `SHORT_INPUT` | decode で入力が終わった。配列の後ろの field が入る分が無い時もこれ。続きが届けば decode できるかもしれない |
| `INVALID` | decode: .bgn の検査、長さの決まった範囲 (`input.subrange(n)`、`input = data`) の中で足りない、範囲の offset が負 |
| `VALUE` | encode: .bgn の検査、値が bit 数に入らない、要素の数が長さと違う、union が条件と別の case を持つ、範囲に書いた byte 数がその長さと違う (`length mismatch`) |
| `UNSUPPORTED` | 生成した code がまだできない形 (`a subrange with an offset cannot be written yet` など) |
| `UNSPECIFIED` | 配列の index が外れた、0 で割った |

`decode` に string でない物を渡した、`pos` が string の中に無い、などの使い方の誤りは今までどおり string の error。

```lua
local ok, e = pcall(m.Frame.decode, buf)
if not ok then
    if type(e) == "table" and e.kind == "SHORT_INPUT" then
        -- 続きを待つ
    else
        print("decode failed: " .. tostring(e))
    end
end
```

### 2027-01-02 までの形からの変更

前は error は string (`"unexpected EOF: need 5 bytes but got 1"`、`"Tail.body: check failed: ..."`、`"length mismatch"`) だった。
`tostring(e)` で文を取っていた所はそのまま動く (文は `<path>: <what>` になり、読み込みの失敗は `input ends: 5 bytes needed, 1 left`)。
`string.find(e, ...)` のように string として扱っていた所は `tostring(e)` を通すか、`e.kind` を見る。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v:value(state)` は `v:value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
