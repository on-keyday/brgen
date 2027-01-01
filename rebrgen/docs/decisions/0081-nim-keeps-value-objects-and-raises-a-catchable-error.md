# ebm2nim は値の object に読み、失敗を CatchableError で投げ、Defect に頼らない

## 日付

2027-01-01

## 状態

案 (2027-01-01)。

## 判断

ebm2nim は 1 つの `.nim` (1 つの module) を出す。標準 library だけを使う。手元で確かめたのは Nim 2.4.4。
ARC / ORC (Nim 2 の既定) と `--mm:refc` のどちらでも、値の意味は同じ (写しの probe を両方で動かした)。
符号付きの桁あふれ、代入の写し、引数の写しは、unictest のほか test/array_copy と narrow_overflow.bgn で他の言語と同じになる事を見る。

| 点 | 決め事 | 確かめた / 見込み |
| --- | --- | --- |
| format | `object` (値)。field はそのまま。公開の型と field に `*` | 確かめた |
| 整数の field | `uN` は `uint8/16/32/64` の入る物、`iN` は `int8/16/32/64`。u3 や u24 は入る型に置き、encode で幅を調べる。64 bit を超える物は断る | 確かめた |
| 整数の計算 | 型の幅で回る (.bgn と同じ)。符号なしは Nim の演算がそのまま回る。符号付きは `+%` `-%` `*%` (回る演算)。`/` `%` は 0 の方向 (Nim の `div` `mod` と同じ、ADR 0056) だが、0 割りと `low / -1` は runtime の関数が先に調べる。shift は幅以上の量を runtime の関数が 0 (か符号) にする | 確かめた |
| 型の変換 | 狭める変換は mask して `cast`。範囲を調べる所 (encode) は生成した code が比べ、`Value` の失敗にする | 確かめた (`uint8(300)` は検査なしで 44) |
| 失敗 | `BgnError = object of CatchableError` に `kind` (`ShortInput` `Invalid` `Value` `ShortOutput` `Unsupported`、ADR 0074)、`path`、`offset` (無い時 -1)、`needed` (無い時 0)。`msg` は ADR 0074 の文。生成 code の中で `raise` し、公開の `decode` / `encode` もそのまま投げる (Nim の標準の流儀) | 確かめた |
| Defect | 正しさを頼らない。添字、長さ、0 割り、variant の腕、shift の量、変換の範囲は、生成した code が先に調べて `BgnError` を投げる。試験は `-d:danger` でも通す (Defect が消えても同じ結果になる事を見る) | 下の表 |
| 共用体 (format の union) | variant object `case kind: <Format><Field>Kind`。腕ごとに別の object 型 (Nim は腕の間で field 名を共有できないため)。どの腕も無い時は `Unset`。腕を変える時は値ごと作り直す (`u = U(kind: kA)`)。getter は `kind` を比べてから読む (`FieldDefect` に頼らない) | 確かめた |
| 共用体 (共通の型の無い値) | 同じく variant object `<Format><Field>`、腕は `V0`、`V1` … (ebm2ocaml と同じ名前の付け方) | 見込み |
| 写し | `object`、`seq`、`string` の代入は写し (ARC は動かせる所だけ動かす)。代入 = 写しを言語がそのまま満たす | 確かめた |
| 写し (例外) | 自分を含む format は `ref object` なので共有になる。`value_copy` の `value_sharing` を RECURSIVE_STRUCT と PTR だけにし、写す所で生成した `bgnCopy` を呼ぶ | 見込み |
| 引数の共有 | Nim は大きい値の引数を参照で渡す。`proc f(h: var Holder, b: Big)` に `h.big` を渡すと、`h` を書き換えた後の `b` が変わる。関数が他の値を書き換える時は、共有になる型の引数を入口で写す (`let b = b`) | 確かめた (共有が起きる事) |
| mutable | 書き換わる局所変数だけ `var`、他は `let` (`ebmcodegen/stub/state_flow.hpp`)。decode / encode / setter は `this: var T` | 見込み |
| 名前 | Nim の名前は頭の 1 文字の後の大文字小文字と `_` を区別しない (`fooBar` = `foo_bar` = `foobar`)。重なりは、頭の文字 + 残りを小文字にして `_` を除いた形で比べる。.bgn の名前 (型、field、fn、enum の member、変数) が重なれば、2 つの名前と行を挙げて error にする (`ebmcodegen::util::check_member_names` と同じ文。番号は付けない、ADR 0044)。生成器が付けた名前 (`tmp12` など) は利用者の名前と重ならない形にする。予約語は backtick で囲む。頭や末尾の `_` と `__` は書けないので変える。ASCII でない文字 (絵文字も) はそのまま使える | 確かめた |
| enum | `distinct` の整数型 (`type Kind* = distinct uint8`) と、member の定数。知らない値もそのまま持つ (Nim の `enum` は知らない値を持てず、変換は `-d:danger` で検査されない) | 確かめた |
| 読む入口 | `Message.decode(data: openArray[byte], pos = 0): (Message, int)` (値と次の位置)。`string` の版も出す (`toOpenArrayByte`)。中の関数は `openArray[byte]` と `var int` の位置を渡す | 確かめた (openArray と部分の view) |
| subrange | `data.toOpenArray(a, b)` の view で、写さない | 確かめた |
| 書く口 | `encode(v): seq[byte]`、`encodeTo(v, buf: var seq[byte])` (後ろに足す)。書く先は伸びるので `ShortOutput` は出ない | 見込み |
| append が伸びる形 | `seq.add` (倍々に伸びる)。byte 列も `seq[byte]` | 見込み |
| 再帰 | `ref object`。無い事は `nil`。値の要る所では `nil` を `Invalid` にする | 確かめた (ref で再帰が書ける事、共有になる事) |
| 浮動小数点 | f32 は `float32`、f64 は `float64`。f32 を `float32` のまま持てば signaling NaN の bit は残る。`float64` を通すと quiet NaN になる (`0x7f800001` → `0x7fc00001`) ので、f32 の値を `float64` に通さない。f16 は runtime が bit から作り、`float32` で持つ | 確かめた (NaN) |
| 版 | Nim 2.4.4 で確認 (文書にはこれだけを書く)。CI は image と同じ公式の 2.4.4 の tar.xz を sha256 つきで入れる (Ubuntu 26.04 の apt は 2.2.4) | 確かめた (2.4.4) |

## Defect と `-d:release` / `-d:danger` (Nim 2.4.4 で確かめた)

| 検査 | 既定 | `-d:release` | `-d:danger` |
| --- | --- | --- | --- |
| 添字の外 (`IndexDefect`) | 出る | 出る | 消える (範囲外を読む) |
| 符号付きの桁あふれ (`OverflowDefect`) | 出る | 出る | 消える (回る) |
| `low(int64) div -1` | `OverflowDefect` | 同じ | 消える |
| variant の違う腕 (`FieldDefect`) | 出る | 出る | 消える |
| 0 割り | SIGFPE で落ちる (Defect でもない) | 同じ | 同じ |
| 符号なしへの変換 (`uint8(300)`) | 検査しない (44) | 同じ | 同じ |
| 幅以上の shift (`1'u32 shl 40`) | 検査しない (256) | 同じ | 同じ |

Defect は `--panics:on` では捕まえられず、`-d:danger` では消える。だから生成した code は Defect を 1 つも起こさない事を目指し、
試験は `-d:danger` で compile した物でも同じ結果になる事を見る。

## 動機

- Nim の `object` と `seq` は値なので、.bgn の「代入は写し」(ADR 0072 の周辺、ebm2ocaml の決定) を、写しの判定なしで満たせる。
  写しが要るのは `ref` (再帰) と、参照で渡る引数だけ。
- `CatchableError` は Nim の普通の失敗の形で、`try` / `except BgnError as e` で受けられる。Result 型は標準 library に無い。
- `openArray[byte]` と `toOpenArray` で、入力も subrange も写さずに読める。

## 代替案

- **公開の口を Result (自前の object) にする**: 標準に無く、利用者が型を覚える事になる。例外の方が Nim らしい。要るなら後で `tryDecode` を足す。
- **Nim の `enum`**: 知らない値を持てない。
- **全部の整数を `int` (64 bit)**: 幅の検査と回り方を全部の式で書く事になり、u64 が入らない。
- **Defect を `try` で捕まえる**: `--panics:on` と `-d:danger` で壊れる。

## これは X を意味しない

- JS backend (`nim js`) は対象外 (`cast` と 64 bit の整数が C と違う)。
- `{.raises.}` の注釈はまだ付けない。
