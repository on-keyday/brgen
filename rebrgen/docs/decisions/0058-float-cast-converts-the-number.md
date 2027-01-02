# f32(x) は数の変換、bit の読み替えは from_bits と to_bits で書く

## 日付

2026-12-27

## 判断

1. `f16(x)`、`f32(x)`、`f64(x)`、`u32(f)`、`<f32>(x)` は、どの言語でも数の変換にする。
2. bit の読み替えは `f32.from_bits(x)` と `f.to_bits()` で書く (f16、f64 も同じ)。
   `from_bits` の引数と `to_bits` の戻りは、**同じ幅の符号なし整数だけ** (f16 は u16、f32 は u32、f64 は u64)。
   整数の定数は、値が幅に収まれば良い。
3. float から整数へは 0 の方向に切り捨てる。範囲の外と NaN は、decode と encode の中では失敗、定数は生成時の error にする。
4. 整数から float、広い float から狭い float へは、最も近い値に丸める。中間の値は偶数側に丸める。
5. `f32(x)` と `f16(x)` で、有限の値が変換先の範囲を超え、最も近い値への丸めで無限大になる時は、decode と encode の中では失敗、
   定数は生成時の error にする。丸めて最大値になる値は失敗ではない。元の値が無限大や NaN なら、そのまま変換する。
6. encode で、有限の値が field の幅 (f32、f16) の範囲を超え、丸めた結果が無限大になる時は失敗にする。
   5 と同じ境界で、元から無限大と NaN の値は書ける。0.1 の丸めや、小さい値が 0 になる事は失敗にしない。

外せる物:

| 設定 (`config.<lang>.<名前>` / `--<名前>`、既定は false) | 外れる物 |
|---|---|
| `native_float_cast` | 4 の丸めと補助の関数、5 の検査。その言語の普通の変換を出す。3 の検査は残る。f16 の型が無い言語の `f16(x)` は、その言語で f16 を持つ型 (f32 か f64) への変換だけで、f16 の精度に丸めない |
| `no_encode_range_check` ([[0051-encode-int-range-is-a-length-check]]) | 6 の検査 |

## 動機

- **write once generate any language code**。今の `f32(a)` は、go、zig、llvm では bit の読み替え、
  ほかの言語では数の変換で、ts では値が変わらず、c では compile できない。同じ `.bgn` が違う値を読む。
- 数の変換を短い書き方に当てるのは、`u32(x)` などほかの cast がどれも値の変換だからである。
- float から整数への範囲外は、言語ごとに、端の値、未定義、例外、大きい整数のまま、と分かれる。
  間違った値のまま先へ進むより失敗にする ([[0056-division-rounds-toward-zero-and-fails-on-zero]] と同じ考え)。

## 書き方の規則

```
format Sample:
    raw :u32
    x := f32.from_bits(raw)          # raw の bit を持つ f32
    n := u32(x)                      # 数の変換。1.5 は 1。NaN と範囲の外は失敗
    b := x.to_bits()                 # u32。raw と同じ bit
    one := f32.from_bits(0x3f800000) # 定数は u32 に収まれば良い
    inf := f32.from_bits(0x7F800000) # 無限大をわざと入れる時の書き方。f16 は 0x7C00
```

範囲の境界 (負の側も同じ):

| 変換先 | 最大値 | 最大値に丸まる値 | 無限大に丸まる最小の値 (ここから失敗) |
|---|---|---|---|
| f32 | `0x7f7fffff` = 2^128 - 2^104 | 2^128 - 2^103 より小さい値 | 2^128 - 2^103 |
| f16 | `0x7bff` = 65504 | 65520 より小さい値 | 65520 |

次は生成時の error にし、書き直し方を示す。

| 書いた物 | 案内 |
|---|---|
| `f32.from_bits(s)` で `s :i32` | `f32.from_bits(u32(s))` と書く |
| `f32.from_bits(w)` で `w :u64` や `w :u16` | `u32(w)` と書く |
| `f32.from_bits(0x100000000)`、`f32.from_bits(-1)` | 定数が 32 bit の符号なしに収まらない |
| `fl32.from_bits(x)`、`fb32.from_bits(x)` | `f32.from_bits(x)` と書く。bit の読み替えは値の話で、byte 順は無い |

`from_bits` は float の型の名前の直後、`to_bits` は float の値の直後だけで特別に扱う。
同じ名前の field や `fn` は、今のまま使える。

## AST の形

`Cast` に印を足さず、新しい node `BitCast` (`node_type` は `bit_cast`) を足す。
印を足す形だと、知らない generator が bit の読み替えを黙って数の変換として出すからである。

| field | 中身 |
|---|---|
| `base` | 元の `Call`。callee は member が `from_bits` か `to_bits` の `MemberAccess` |
| `target` | 読み替える値。`from_bits` では引数、`to_bits` では `.` の左の式 |
| `expr_type` | `from_bits` では `FloatType`、`to_bits` では同じ幅の符号なしの `IntType` |

- どちら向きかは `expr_type` の種類で分かる。別の印は持たない。
- parser は `Call` と `MemberAccess` のまま読む。`to_bits` は左の式の型が要るので、型付けの段で置き換える。
  JSON に出る時は `bit_cast` だけになる。
- 引数の整数の定数には、型付けの後で同じ幅の符号なしの型が付く。
- 数の変換は、今までどおり `Cast` である。

EBM では `TYPE_CAST` のままで、`CastType` に数の変換の `FLOAT_TO_INT`、`INT_TO_FLOAT`、`FLOAT_TO_FLOAT` を足す。
`FLOAT_TO_INT_BIT` と `INT_TO_FLOAT_BIT` は、`BitCast` と、float の field の読み書きに使う。

## 状態

- 実装した。範囲の境界は `rebrgen/src/test/float_cast.bgn` と `rebrgen/test/encode_range` で試す。
- 5 の検査は EBM では `LENGTH_CHECK` の `FLOAT_CAST_RANGE`、6 は `ENCODE_FLOAT_RANGE` で、生成器が外せる。
  3 の検査は、割り算の検査と同じ普通の `if` で、外せない。
- 定数の変換は ebmgen で計算し、生成 code には bit の決まった定数で出る。
- 第 1 世代の json2* は `bit_cast` を見ると「対応していない」と言って止まる。
- wuffs は float を持たないので、これらの変換を断る。hike は f16 だけを断る (f32 と f64 は変換できる)。
  rmw は float を bit のまま持ち、変換と四則の時だけ数に直す。3 の検査が無い `fn` の中で範囲を超えると、rmw は実行を止める。

## これは X を意味しない

- **`from_bits` と `to_bits` で、NaN の bit が必ず残る、という意味ではない。** float を f64 でしか持たない言語では、
  f32 と f16 の signalling NaN が quiet に変わる。field の読み書きで起きる事と同じで、許す。
  該当するのは Python、Ruby、Lua、PHP、TypeScript、JavaScript、Dart。Ruby では f32 の NaN の符号と中身も失われる。
  f16 を持つ型が無い言語は f16 をより広い float で持つので、f64 で持つ Nim と D でも変わる。
- **`fn` の宣言が変わらない、という意味ではない。** 範囲外になりうる変換を持つ `fn` は失敗しうる fn になる
  (ADR 0057、2027-01-02 に追加)。`ebmgen --no-function-check` で切った時は、各言語の動きになる。
- **float の field の byte 順が変わる、という意味ではない。** `x :fl32` は今までどおり書ける。

## 代替案

- **`f32(x)` を bit の読み替えにする (今の go、zig、llvm)**: 却下。ほかの cast と意味が違い、整数を float にする方法が無くなる。
- **`from_bits` に同じ幅の符号付きも許す**: 却下。どの幅の何を読むかが、書いた人にも生成 code にも曖昧になる。
- **範囲を超えた `f32(d)` を無限大にする (多くの言語の普通の変換)**: 却下。有限の値が黙って無限大に変わる。
  無限大が要る時は `from_bits` で書ける。
- **float から整数への範囲外を端の値に寄せる (Rust と同じ)**: 却下。`fn` の中でも値は決まるが、間違いに気付けない。
