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
| format | `object` (値)。field はそのまま。公開の型と field に `*`。固定長の配列は `array[N, T]` (長さが型に入る。seq にして field 既定値 `= newSeq[T](N)` で長さを持たせる形は、Nim 2.4.4 でその object の seq を写すと SIGSEGV になるのでやめた)。seq から入れる所は `bgnToArr[N, T](v)` で要素数を見て写す。field 既定値は使わない (Nim は型の宣言の所で既定値の式を調べるので、後で宣言する format を作れない)。0 でない値 (再帰の format の `ref`、その配列、それを持つ format) は、format を作る所 (`T(next: bgnNewOf(Next(...)))`、共用体の腕の切り替え、公開の decode) で書く。大きな固定長の配列も object の中に直に入る (変数なら stack)。decode してから encode する時、値は stack に 3 つ程 (decode の中の obj、返す tuple、呼んだ側の let) 置かれる。試した結果 (Nim 2.4.4、debug と -d:release で同じ): `[65536]u8` は stack 8 MB の main でも thread (Nim の既定 2 MB) でも落ちない。`[1048576]u8` は main では落ちないが thread では SIGSEGV。`[4194304]u8` は main でも SIGSEGV。example/ の一番大きい固定長は `[3968]u8`。黙って落ちないよう、要素の byte 数の合計が 64 KiB を超える固定長の配列は、生成の時に warning を出す (ref に置く形は、写す時の値の意味を保つ hook が要るので、今はしない) | 確かめた |
| 順番 | Nim は使う前に宣言が要る。型は 1 つの `type` の節、その後に enum の定数と共用体の腕、大域変数、全部の proc の前方宣言、proc の本体 | 確かめた |
| 整数の field | `uN` は `uint8/16/32/64` の入る物、`iN` は `int8/16/32/64`。u3 や u24 は入る型に置き、encode で幅を調べる。64 bit を超える物は断る | 確かめた |
| 整数の計算 | 式の中の整数は `int64` (ebm2swift と同じ規則)。field、引数、配列の要素は幅の型に置き、入れる時に下の bit を取る (`bgnKeep(T, v)`、幅で切るのはこの 1 つだけ。幅の規則を全部の言語でそろえる時はここを変える)。`+` `-` `*` は `+%` `-%` `*%` (64 bit で回る。64 bit どうしが回る時も Swift の `&+` と同じ値)。`/` `%` は 0 の方向で、0 割りは `BgnError`、`low(int64) / -1` は `low(int64)` (runtime の `bgnDiv` `bgnMod`)。shift は `bgnShl` `bgnShr` `bgnSar` (64 以上は 0 か符号) | 確かめた (unictest) |
| u64 | `int64` にその bit を持つ。比較 (`bgnUlt`)、割り算と余り (`bgnUdiv` `bgnUmod`)、右 shift (`bgnShr`)、float への変換 (`bgnU2f`) は符号なしで行う。unsigned_length_compare、signed_unsigned_compare、unary_u64、division の入力で見る | 確かめた (unictest) |
| 型の変換 | 狭める変換は `bgnKeep` (mask して `cast`)。範囲を調べる所 (encode) は生成した code が比べ、`Value` の失敗にする | 確かめた (`uint8(300)` は検査なしで 44) |
| 失敗 | `BgnError = object of CatchableError` に `kind` (`ShortInput` `Invalid` `Value` `ShortOutput` `Unsupported`、ADR 0074)、`path`、`offset` (無い時 -1)、`needed` (無い時 0)。`msg` は ADR 0074 の文 (`Message.body: input ends: 5 bytes needed, 1 left`)。`needed` は足りない byte 数 (読みの大きさでなく)。長さの分かる範囲 (`input.subrange(n)`、`[n]u8` の bytes からの `input = data`) の中で足りない時は、続きを足しても直らないので `Invalid` (reader が `bounded` を持つ。test/range_short が見る)。生成 code の中で `raise` し、公開の `decode` / `encode` もそのまま投げる (Nim の標準の流儀) | 確かめた |
| Defect | 正しさを頼らない。添字、長さ、0 割り、variant の腕、shift の量、変換の範囲は、生成した code が先に調べて `BgnError` を投げる。試験は `-d:danger` でも通す (Defect が消えても同じ結果になる事を見る) | 確かめた (unictest の danger の組 2286 件。壊した入力 11364 件 (8 file の 35 format の正しい入力を全部の長さで切り、1〜3 byte を変えた物) で、既定は 0/10/20 以外で終わらず、-d:danger と終わり方と出力が同じ) |
| 共用体 (format の union) | `<Format><Field>Union = object` に `kind: int` (0 は無い、i + 1 は腕 i) と全部の腕 `m0` `m1` … を持つ。腕は `u.arm0` (kind を調べて `BgnError`、var の版もある)。腕を変える時は値ごと作り直す (`u = U(kind: 2)`)。Nim の variant object は、腕を変えるのに値ごと作り直す事と、違う腕の読みが `FieldDefect` (`-d:danger` で消える) である事から使わない。腕の全部を持つので大きさは腕の和 | 確かめた |
| 共用体 (共通の型の無い値) | 同じ形の object (field か property の名前から `<Format><Name>Union`、無ければ `BgnUnion<id>`) | 確かめた |
| 写し | `object`、`seq`、`string` の代入は写し (ARC は動かせる所だけ動かす)。代入 = 写しを言語がそのまま満たす | 確かめた |
| 写し (例外) | 自分を含む format は `ref object` なので共有になる。`value_copy` の `value_sharing` を RECURSIVE_STRUCT と PTR だけにし、写す所で生成した `bgnCopy` を呼ぶ | 確かめた (test/array_copy) |
| 引数の共有 | Nim は大きい値の引数を参照で渡す。`proc g(self: var T, p: seq[uint8])` に `self.d` を渡すと、`self.d` を書き換えた後の `p` が変わる。self か状態を変える関数は、配列と format の引数を入口で写す (`let p = bgnCopy(p)`)。`let p = p` や `var p = p` は、変えない変数を ARC が引数の view (cursor) にするので写しにならない | 確かめた (test/array_copy の ParameterOfField) |
| mutable | 局所変数は `var`。decode、setter、self を変える関数 (`ebmcodegen/stub/state_flow.hpp` の changes_self) は `self: var T`。状態変数と RuntimeState の引数は `var` (呼んだ側と共有)。共用体の腕の field を変える setter のために、getter と同じ本体から `nameVar(self: var T): var T` を出す (無い時は `BgnError`) | 確かめた |
| 名前 | Nim の名前は頭の 1 文字の後の大文字小文字と `_` を区別しない (`fooBar` = `foo_bar` = `foobar`)。重なりは、頭の文字 + 残りを小文字にして `_` を除いた形で比べる。format の member (`check_member_names` に比べ方を渡す)、型と関数 (file の scope)、enum の member が重なれば、2 つの名前と行を挙げて error にする。番号は付けない (ADR 0044)。生成器が付けた名前は `tmp<id>` `BgnStruct<id>` `bgnField<id>` など。予約語は backtick で囲む。頭や末尾の `_` と `__` は書けないので `x_a`、`a_x`、`a_b` にする。`result` `self` `Option` など生成した code が使う名前 (と `bgn` で始まる名前) は後ろに `X` を付ける。ASCII でない文字 (絵文字も) はそのまま使える | 確かめた |
| enum | `distinct` の整数型 (`type Kind* = distinct uint8`) と、member の定数 `Kind_member`。知らない値もそのまま持つ (Nim の `enum` は知らない値を持てず、変換は `-d:danger` で検査されない)。template (`Kind.member`) にしないのは、Nim では型と定数と template が同じ scope にあり、member `INTEGER` と format `Integer` が重なるため | 確かめた |
| 読む入口 | `Message.decode(data: openArray[byte], pos = 0): (Message, int)` (値と次の位置)。`string` の版も出す (`toOpenArrayByte`)。中の proc は `decode(self: var T, r: var BgnReader)` (同じ名前の overload)。`BgnReader` は入力の先頭への pointer と長さと位置で、入力を写さない (decode の間だけ使う) | 確かめた |
| subrange | `r.bgnTake(n)` で同じ入力の一部を指す reader を作り、写さない | 確かめた |
| 書く口 | `encode(v): seq[byte]`、`encodeTo(v, buf: var seq[byte])` (後ろに足す)。encode が object を変える時 (別の field の bytes から書く field) は写しを変える。書く先は伸びるので `ShortOutput` は出ない | 確かめた |
| append が伸びる形 | `seq.add` (倍々に伸びる)。byte 列も `seq[byte]` | 見込み |
| 再帰 | 自分を含む format の参照は `ref T`。新しい値では、他の言語と同じく中身のある値を作る (`bgnNewOf(T(...))`、自分の中の自分は空の `(ref T)()`)。無い事は `nil`。proc を呼ぶ時は `bgnDeref` (`nil` は `Invalid`)。ref を返す getter の先を変える時は、その ref を通して変える | 確かめた (unictest の recursive_*) |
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
