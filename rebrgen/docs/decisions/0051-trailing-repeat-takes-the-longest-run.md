# 入力の末尾の `[..]T(v)` は、v が続く限り最大に取る

## 日付

2026-12-25

## 判断

`content :[..]u8`、固定長の field、`zeros :[..]T(v)` の順に並ぶ format では、decode は入力 (範囲) の末尾から
v に合う要素が続く限り最大に `zeros` に入れ、その前を固定長の field、残りを `content` にする。encode は、
そのまま書くと decode で別の区切りになる値を失敗にする。その検査を作れない形は生成時の error にする。

## 動機

- **enough to represent formats**。TLS 1.3 の `TLSInnerPlaintext` (RFC 8446 5.2, 5.4) は、受信側が末尾から
  0 でない byte を探して型を知る。前から読むだけでは区切りが決まらず、これまで書けなかった
  (`example/tls_record.bgn` は長さ 4 byte の field という誤った形になっていた)。
- **easy to write and read**。「全部の要素が v」という `[..]T(v)` の意味は変えず、並べるだけで書ける。
- 黙って往復しない byte 列を書かないため。`type` が 0 の値をそのまま書くと、decode は `content` の最後の
  byte を `type` と読む。

## 具体例

```
format TLSInnerPlaintext:
    content :[..]u8
    type :ContentType
    zeros :[..]u8(0)
```

| 入力 | content | type | zeros |
| --- | --- | --- | --- |
| `68 69 16` | `68 69` | 22 | 空 |
| `01 00 15 00 00` | `01 00` | 21 | 0 が 2 個 |
| `15` | 空 | 21 | 空 |
| `00 00 00` / 空 | decode は失敗 (`type` の分が残らない) | | |

ebmgen (`convert/decode.cpp` の `scan_trailing_repeat`) が次の形に下ろす。EBM の構造は増えない。

```
rest = peek(残りの長さ)
run = 0
for:
    if 残りの長さ - run < sizeof(T): break
    if T(rest[残りの長さ - run - sizeof(T) ..]) が v に合わない: break
    run += sizeof(T)
content の長さ = 残りの長さ - 固定長の field - run
```

- **T が 1 byte でない時**: 末尾から T の幅ずつ見る。残りの長さが T の幅で割り切れなくても失敗にせず、
  端数は `content` に入る (`AA BB 00 01 01 00` を `[..]u8`、`u16`、`[..]u16(0x0100)` で読むと、`content` は `AA BB`)。
- **encode の検査**: `zeros` の直前の sizeof(T) byte が v に合えば失敗にする。直前の field から計算できるのは、
  T と幅も byte order も同じ整数 / enum、T が 1 byte なら byte 境界に揃った整数、それらの固定長の配列。
  固定長の field が無ければ `content` の最後の要素を見る (空なら検査は要らない)。
- **生成時の error**: 上の形で計算できない直前の field (入れ子の format、bit 群、幅や byte order が違う整数)、
  幅が 8 / 16 / 32 / 64 bit でない T、byte order が実行時に決まる 2 byte 以上の T、値のある `[..]` が 2 つある形、
  引数の無い `[..]` が 2 つある形、間の field の合計が byte に揃わない形。

## これは X を意味しない

- **一般の backtracking ではない。** 最大に取った後で固定長の field が足りなければ失敗で、`zeros` を減らして
  やり直すことはしない。全部 0 の入力は RFC でも error。
- **終わりの分からない stream から読めるようになる、という意味ではない。** 残りの長さが要るのは、これまでの
  「`[..]` の後ろに固定長の field」と同じで、扱いも同じにする (go の std-io は seek できない reader を
  最後まで読む、rust と zig は seek を要求する)。
- **`[..]T(v)` 単独の意味は変わらない。** 前に `[..]` が無ければ、これまでどおり残り全部を読んで要素を確かめる。
- **`rest` は公開の API ではない。** 生成 code の中の局所変数で、decode の後には残らない。

## 代替案（あれば）

- **`zeros` の分だけ後ろから 1 byte ずつ seek して読む**: 却下。覗いた写しは要らないが、backend 全部に
  「範囲の中の任意の位置を読む」手段が要り、EBM に今それを表す物が無い。
- **`content` 以降を buffer に読み、その buffer を入力に差し替えて field を読む**: 却下。入力の差し替えが
  今動くのは go だけだった。
- **`content` に全部読んでから切り詰める**: 却下。配列を縮める操作が EBM に無く、固定長の field を配列から
  組み立て直すことになる。

採った形の費用は memory で、stream から読む backend では一時的に範囲の約 2 倍を使う (`rest` と各 field)。
c、llvm、go の slice から読む形、rust の `--zero-copy` で slice から読む形では、`rest` は入力を指すだけで写しは無い。
