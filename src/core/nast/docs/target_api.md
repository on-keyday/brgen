# 各言語の生成物の API 像 (draft)

2026-11-18。nast のバックエンドが目指す「その言語で自然な API」を言語ごとに定める案。
**今の ebm2<lang> の出力を正解として写したものではない** — 基準は各言語の標準
ライブラリと定着した慣習で、ebm2<lang> の出力 (`rebrgen/save/api/` に udp / http2 を
全言語で生成して並べた) は「今どうなっているか」の比較材料として使う。

決めることは言語を問わず同じなので、先に軸を並べ、そのあと言語ごとに埋める。
決め切れていないところは末尾の「未決」に寄せた。

## 共通の約束 (全言語)

1. **外部の runtime に依存しない** (ADR 0022)。標準ライブラリだけ。生成物の中に
   小さな補助を抱えるのはよいが、次の 2 に反しない形で
2. **別々の .bgn から生成したものを同じ単位 (Go のパッケージ / Rust のモジュール /
   C の翻訳単位の集まり / Java のパッケージ …) に並べて置ける**。生成器が持ち込む
   補助の名前が衝突しないこと (ebm2go がその場展開にこだわる理由の 1 つ。memory
   `project_go_inline_same_package`)。言語ごとに「その場に展開する」「名前に .bgn
   由来の接頭辞を付ける」「別の 1 ファイルに出して共有する」のどれかを選ぶ
3. **union は有効な腕しか読めない形**を既定にする (直和型のある言語は直和型)。
   ヒープを避けたい用途向けに平らな形を選べる (ebm2go の `config.go.union = "noheap"`
   と同じ仕組みを全言語に: `config.<lang>.union`)
4. **エラーはどの field で起きたかを持つ** (`Format::field`、walker が決める)。
   言語の慣習の失敗の表し方 (error 値 / Result / 例外 / 戻り値のコード) に載せる
5. **バイト列は、言語が許すなら入力を借りる (zero-copy) 口と、所有する口の両方**。
   借りる口は「入力のバッファを書き換えない」前提を API の型か文書で示す
6. **入力はバッファからとストリームからの両方、出力はバッファへ足すとストリームへ
   流すの両方**。ストリームへ流す口は全体を一度組み立てない (今の nast2go の
   `Write` は Append してから 1 回で書くので、この約束をまだ満たしていない)
7. 名前は言語の慣習に合わせる (型は各言語の型の綴り、field は Go なら CamelCase、
   Rust / Python なら snake_case …)。Go の型の名前は、大文字で始まる名前なら書かれたとおり
   (`IMAGE_FILE_HEADER`。ebm2go、nast2ts と同じ)、小文字で始まる名前は CamelCase。
   生成器の採番した名前 (`tmp688` / `Variant90`) を
   公開しない (ADR 0044)

## 軸

| 軸 | 決めること |
| --- | --- |
| 値 | struct / class / record のどれか、既定値、比較できるか |
| union | 直和型か、平らか、有効な腕の読み方 |
| バイト列 | 借りるか所有するか、固定長は配列か |
| decode | バッファから (読んだ長さか残りを返す) / ストリームから / 1 つ丸ごと (余りはエラー) |
| encode | 新しいバッファ / 既存のバッファへ足す / ストリームへ / 必要な長さを先に知る |
| エラー | 型と、field の場所の持たせ方 |
| 並べて置く | 生成物どうしの衝突の避け方 |

## 言語ごと

### Go

- 値: `type X struct`、公開 field は CamelCase。比較は `==` が使える形 (スライスを含む
  ものは除く)
- union: どの腕にも同じ Go の型の field があれば普通の field。それ以外は腕ごとの型
  `X_<腕>` に入れ、X の `Variant` がどれか 1 つを指す
  - 既定は interface (nil はどの腕でもない)。`config.go.union = "noheap"` か
    `--union noheap` では、全部の腕を並べた struct (`Arm` がどの腕か、0 はどれでもない)
  - 近い方が勝つ: format の中 > 外側の format > file の先頭 > flag > 既定。知らない値、
    同じ場所の 2 回書き、format と file の直下でない所は error (`backend/union_mode.hpp`)
  - どちらの形でも accessor `Name() (値, bool)` と `SetName(値) bool`。setter は今の腕に
    だけ書き、腕に無い field と入らない値は false。整数の型が違えば広い方、長さの違う固定長の
    配列はスライス。1 つの型にできなければ accessor は無い
  - 腕の名前は .bgn の条件から作る (`X_MAXIMUM_SEGMENT_SIZE`、`X_126`、`X_1To3`、`X_LenGt0`、
    既定の腕は `X_Default`)。`Default` / `Variant` / `Arm` という名前の腕には `_` を足す
  - 2 つ目からの分岐は `Variant_<対象>`。encode は条件の選んだ腕と Variant が違えば error
- バイト列: `[]byte` (decode のスライスの口は入力を借りる)。固定長は `[N]byte`
- decode: `DecodeSlice(buf []byte, off *int) error` / `Read(r io.Reader) error` /
  `UnmarshalBinary(data []byte) error` (標準の `encoding.BinaryUnmarshaler`、余りは
  エラー)
- encode: `AppendBinary(b []byte) ([]byte, error)` (Go 1.24 の `encoding.BinaryAppender`) /
  `MarshalBinary() ([]byte, error)` / `WriteTo(w io.Writer) (int64, error)`
  (`io.WriterTo`。field ごとに流す)
- 事前のサイズ: `EncodedSize() (int, error)`。書かずに数える (walker の 4 つ目の
  口)。`AppendBinary` の前に `make([]byte, 0, n)` で確保を 1 回にできる。error は
  encode が失敗する値 (長さの不一致など) をここでも同じ理由で断るため
- エラー: `error`。field の場所を持つ型 (`*DecodeError{Field string; Err error}`) を
  返し、`errors.Is(err, io.ErrUnexpectedEOF)` で元を辿れる
- 並べて置く: パッケージ直下に補助を出さない (その場に展開)
- 今の ebm2go / nast2go との差: 標準の interface (`BinaryUnmarshaler` / `BinaryAppender` /
  `WriterTo`) の名前に合わせていない。ebm2go の `Decode([]byte) ([]byte, error)` と
  unictest のハーネスが使う名前は残す

### Rust

- 値: `pub struct X`、`#[derive(Debug, Clone, PartialEq, Eq, Default)]`
- union: `pub enum` (腕ごとの variant)。判別に使う field との整合は encode で検査
- バイト列: 借りる口は `X<'a>` に `&'a [u8]`、所有する口は `Vec<u8>`。同じ型で
  両方は持てないので、借りる型を基本にし `to_owned` 相当を足す案と、所有する型だけに
  する案がある (未決)
- decode: `fn decode(buf: &[u8]) -> Result<(Self, &[u8]), Error>` (残りを返す) /
  `fn read_from<R: std::io::Read>(r: &mut R) -> Result<Self, Error>` /
  `impl TryFrom<&[u8]> for X` (余りはエラー)
- encode: `fn encode_to(&self, out: &mut Vec<u8>) -> Result<(), Error>` /
  `fn write_to<W: std::io::Write>(&self, w: &mut W) -> Result<(), Error>` /
  `fn encoded_len(&self) -> usize`
- エラー: `pub enum Error`、`impl std::error::Error + Display`。field の場所と
  `std::io::Error` を持つ
- 並べて置く: 生成物 1 つが 1 モジュール (`mod x;`)。補助はそのモジュールに閉じる
- 今の ebm2rust との差: union が `Variant90` を持つ struct + accessor (直和型を
  使っていない)。`decode(&mut self, ..)` で既存の値を書き換える形

### C

- 値: `typedef struct x_t { ... } x_t;`、名前は `.bgn` 由来の接頭辞つき snake_case
- union: tagged union (`enum` の tag + `union`)。有効な腕は tag で判別
- バイト列: 借りる口は `const uint8_t* ptr; size_t len;` (入力の中を指す)。所有させない
  (C では誰が free するかが API の一部になるので、生成物は確保しない)
- decode: `int x_decode(x_t* out, const uint8_t* buf, size_t len, size_t* consumed);`
  入力を借りるので確保は不要。可変長の配列は入力を指す
- encode: `int x_encoded_size(const x_t* in, size_t* size);` と
  `int x_encode(const x_t* in, uint8_t* buf, size_t cap, size_t* written);`
  (呼ぶ側がバッファを用意する。足りなければ必要な長さを返す)
- ストリーム: `int x_read(x_t* out, x_reader_t* r);` (`r` は読み出しの関数ポインタと
  文脈)。要素ごとに確保が要る形 (長さの無い配列の要素など) は呼ぶ側の allocator を
  渡す
- エラー: 戻り値の `int` (0 が成功) と、失敗した field を指す
  `const char* x_error_field(int code)` 相当、または `x_error_t` を出力引数で
- 並べて置く: 関数は接頭辞つき。ヘッダだけで使う形なら `static inline`、.c / .h に
  分けるなら補助を 1 つの共有ヘッダ (`#ifndef` で 1 度だけ) に
- 今の ebm2c との差: `DecoderInput` が関数ポインタ (append / reserve / can_read) を
  持ち、確保を生成物の中から呼ぶ (`*_free` がある)。呼ぶ側の用意したバッファに
  閉じる形を基本にしたい

### C++

- 値: `struct X` (集成体)、`namespace` に入れる
- union: `std::variant`
- バイト列: `std::span<const std::byte>` (借りる) / `std::vector<std::byte>` (所有)
- decode: `static std::expected<X, Error> decode(std::span<const std::byte>& in);`
  (C++23)。C++20 なら `Error decode(X&, span&)`
- encode: `Error encode(std::vector<std::byte>& out) const;` /
  `Error encode(std::span<std::byte>& out) const;` / `std::size_t encoded_size() const;`
- 並べて置く: namespace と inline 関数
- 今の ebm2cpp との差: futils (`binary/flags.h` など) に依存している — ADR 0022 の
  「標準ライブラリだけ」から外れる

### TypeScript

- 値: `interface X` (データ) + 関数。class にしない (JSON と行き来しやすい)
- union: `$kind` で見分ける union。分岐ごとに次のどれかになる (`lowering/union_shape`)
  - どの腕にも同じ名前と型の field がある → 普通の field。整数は幅が違っても同じ型と見る
    (腕によって number と bigint に分かれれば bigint)。encode が今の腕の幅に入ることを確かめる
  - field を持つ腕が 1 つだけ → `x?: T`
  - それ以外 → `type X = { … } & ({ $kind: "A"; … } | { $kind: ".."; … } | { $kind: null })`。
    `$kind` は腕の条件 (enum の member の名前、10 進の値、条件の綴り)、既定の腕は `".."`、
    どの腕にも入らなければ `null`
  - 2 つ目からの分岐は `$kind_<分岐の対象の名前>`。別々の腕の中では同じ名前を使い、同じ道筋で
    重なれば外側の名前につなげる (`$kind_a_a`)
  - encode は条件から腕を決め、`$kind` や field の有無と合わなければ EncodeError
- バイト列: `Uint8Array` (decode は `subarray` で借りる)
- decode: `decodeX(buf: Uint8Array, offset?: number): { value: X; offset: number }` /
  `decodeXExact(buf: Uint8Array): X`
- encode: `encodeX(v: X): Uint8Array` / `encodeXInto(v: X, buf: Uint8Array, offset: number): number`
- エラー: `class DecodeError extends Error { field: string }` を throw
- 並べて置く: ES module (ファイルが名前空間)
- 今の ebm2ts との差: `{view, offset, resizeLimit}` の入れ物を渡す形、union の field が
  `field688`
- nast2ts (2026-12-24) で**仮に**決めたこと。ユーザーの確認前なので、変わりうる:
  - 事前のサイズは `encodedSizeX(v: X): number` として公開する (決めたこと 4 の TS 版)
  - `encodeXInto` は書いた後の offset を返す (decodeX が offset を返すのに合わせた)
  - unictest は `--unictest-compat` を付けたときだけ ebm2ts のハーネスが呼ぶ
    `X_decode({view, offset})` / `X_encode({view, offset}, v)` を足す。既定の公開面には出さない
  - encode の失敗は `EncodeError extends Error { field }` (DecodeError と対)。number で正確に
    表せない整数は `RangeError`
  - どの腕も宣言しない field を分岐の外から読むと、decode / encode の失敗 (`DecodeError` /
    `EncodeError`)。fn の中で読んだ時は `RangeError`
  - format の途中の `return` で終わった時、後ろの field は 0 にあたる値、後ろの分岐は
    `$kind: null` (どの腕でもない。Go の nil と同じ)
  - enum の field の型は閉じた literal の union (ebm2ts と同じ)。知らない値も decode はするが、
    型の上では表れない
  - 「既存の値に読む」形 (決めたこと 3) は TS では出さない
  - field の名前は .bgn のまま (`field_name` 1 か所で決める)。camelCase にするかは確認中
  - 期待値が定数の名前つき field のリテラル型 (`reserved: 0`) は未実装 (今は number)
  - 分岐の中の field (union) と、その判別子は未実装。判別子の property の名前は確認中

### Python

- 値: `@dataclasses.dataclass class X`、field は snake_case、整数は `int`
- union: 腕ごとの dataclass の `Union[...]` (3.10 以降は `A | B`)、`match` で分けられる
- バイト列: `bytes` (所有)。借りる口は `memoryview`
- decode: `@classmethod def decode(cls, data: bytes) -> tuple["X", int]` /
  `@classmethod def read(cls, f: typing.BinaryIO) -> "X"` / `from_bytes` (余りはエラー)
- encode: `def to_bytes(self) -> bytes` / `def write(self, f: typing.BinaryIO) -> None`
- エラー: `class DecodeError(ValueError)` (field を属性に持つ)
- 今の ebm2python との差: `decode(self, f)` で既存の値を書き換える形、`__init__` を
  手で書いていて dataclass の既定値を使っていない

### Java

- 値: `public final class X` (可変) か `record` (Java 16+、不変)。生成物は可変 class
  が扱いやすい (decode で埋める)
- union: `sealed interface` + 腕ごとの `record` (Java 17+)
- バイト列: `byte[]` (所有)。借りる口は `ByteBuffer` の slice
- decode: `public static X decode(ByteBuffer in)` (読んだ分 position が進む) /
  `public static X read(InputStream in) throws IOException`
- encode: `public void encode(ByteBuffer out)` / `public byte[] toByteArray()` /
  `public void write(OutputStream out) throws IOException` / `public int encodedSize()`
- エラー: `class DecodeException extends RuntimeException` (field を持つ)。ストリームは
  `IOException`
- 並べて置く: 生成物ごとに 1 つの package か、1 つの外側 class
- 今の ebm2java との差: `BgnInput` / `BgnOutput` という独自の入れ物、全部が
  `BgnGenerated` の内側 class

### C#

- 値: `public sealed class X` (可変)、プロパティは PascalCase
- union: 抽象 record と派生 record (C# に直和型は無い)
- バイト列: `byte[]` / 借りる口は `ReadOnlyMemory<byte>`
- decode: `public static X Decode(ReadOnlySpan<byte> src, out int consumed)` /
  `public static bool TryDecode(ReadOnlySpan<byte> src, out X value, out int consumed)`
  (`Try` の慣習) / `public static X Read(Stream s)`
- encode: `public int Encode(Span<byte> dst)` / `public byte[] ToArray()` /
  `public void Write(Stream s)` / `public int EncodedSize`
- 整数は `System.Buffers.Binary.BinaryPrimitives`
- エラー: `class DecodeException : Exception` (field を持つ)
- 今の ebm2csharp との差: `BgnInput` / `BgnOutput`、`BgnGenerated` の内側 class

### Scala

- 値: `final case class X(...)` (不変、`copy` で変える)
- union: `sealed trait` + 腕ごとの `case class` (Scala 3 なら `enum`)
- decode: `def decode(in: java.nio.ByteBuffer): Either[DecodeError, X]`
- encode: `def encode(out: ByteBuffer): Unit` / `def toBytes: Array[Byte]`
- 今の ebm2scala との差: 命令型の Java の写し (memory の「段階 1」)。関数型化 (不変な
  case class、Either) は段階 2 として未着手だったもの

### Ruby

- 値: `class X` に `attr_accessor`、または `Struct.new(..., keyword_init: true)`
- union: 腕ごとの class (duck typing)
- decode: `X.read(io)` / `X.decode(string)` (BinData gem の `read` と同じ名前の慣習)
- encode: `x.to_binary_s` / `x.write(io)`、整数は `pack` / `unpack1`
- エラー: `class DecodeError < StandardError`

### Zig

- 値: `pub const X = struct { ... }`、既定値つき
- union: `union(enum)` (tagged union)
- バイト列: 借りる口は `[]const u8`、所有する口は `allocator` で確保した `[]u8`
- decode: `pub fn decode(reader: anytype, allocator: std.mem.Allocator) !X` /
  `pub fn decodeSlice(buf: []const u8) !struct { value: X, rest: []const u8 }`
- encode: `pub fn encode(self: X, writer: anytype) !void`
- エラー: error union (`error{ShortInput, ...}`)。field の場所はエラー値に載らないので
  診断用の出力引数で
- 今の ebm2zig との差: union が `Variant90` (tagged union を使っていない)

### Hike

ADR 0049 のとおり、構文は Go、IO とエラーは C の形 (呼ぶ側の `*Decoder` と `int` の
エラーコード、import なし)。上の C の API 像を Go の構文で綴る。

### 別の性質のもの (汎用の codec API ではない)

- **LLVM**: 出力は IR。外から見える API は C の ABI なので、上の C の像に揃える
- **Wuffs**: Wuffs の慣習 (decoder の struct、`io_reader`、中断できる `?` 関数、
  status) がそのまま API。Wuffs の流儀に従い、ここでは決めない
- **P4**: parser の状態機械と deparser。decode / encode の API ではなく、header の型と
  状態遷移が出力
- **Z3**: 正しいメッセージの制約。実行時の API は無い

## 決めたこと (2026-11-18)

- **借りるか所有するか**: 両方。用途で選べるようにする
- **Go の標準 interface**: 既定で足す (`UnmarshalBinary` / `AppendBinary` / `WriteTo`)。
  既存の名前 (`Decode` / `Append` / `Write` など) は既存のプロジェクトの後方互換の
  ために残す。gob は使っていないので `MarshalBinary` 系との衝突は気にしなくてよい
- **decode の形**: 両方 (新しい値を返す形と、既存の値に読む形)
- **事前のサイズの API**: 必須。walker の 4 つ目の IO の口 (数えるだけ) として作る。
  Go では `EncodedSize()` (2026-11-24、Go の節に抜けていたのを補った)
- **可変を既定にする** (不変は「既存の値に読む」形と相容れない)

## 未決 (決めてもらうこと)

残っているのは 4 (C の確保) と 6 (失敗の分類) 。1 / 2 / 3 / 5 は上の「決めたこと」に移した。
記録として元の問いは残す。


1. **借りるか所有するか** (Rust / C++ / C#)。借りる型だけにすると zero-copy だが
   値を入力より長く持てない。両方出すと型が倍になる
2. **Go で標準の interface 名に寄せるか**。`UnmarshalBinary` / `AppendBinary` / `WriteTo`
   に寄せると標準ライブラリから使えるが、ebm2go の名前 (`Decode` / `Append` /
   `Write`) と unictest のハーネスの両方を残すか、ハーネスを直すか
3. **値を書き換えるか新しく返すか** (Python / Rust / Java)。`X.decode(data) -> X` は
   自然だが、state の受け渡しや大きな値の再利用では「既存の値に読む」形が要る
4. **C の確保**。入力を借りる形に閉じると、長さの無い配列の要素 (format の配列) の
   置き場所が無い。呼ぶ側の allocator を渡すか、要素数を先に数える 2 段にするか
5. **不変 (Scala / Java record)** を既定にするか。encode 前に値を組み立てる側には
   可変のほうが書きやすい
6. **呼ぶ側が失敗の種類を見分けられるか** (案のみ、2026-11-24)。
   - 発端: ebm2go (go3) で BGP-4 speaker を書いている peer からの要望。
     RFC 4271 6.1 では、壊れたメッセージに NOTIFICATION で答え、何が悪かったかを
     code/subcode で返す。
     - marker 不一致は 1/1
     - 長さ不正は 1/2
     - 未知の type は 1/3
     - UPDATE 本体の不正は 3/x
   - 現状: 生成された `Read` が先に検査で失敗し、呼ぶ側には型の無い error しか届かない。
     - marker の assertion は `"Assertion failed"`
     - `.. => error("unknown BGP message type")` の arm はその文字列
     - ebm2go の visitor で `errors.New` / `fmt.Errorf` を出す箇所は 21 (2026-11-24 の grep)
     - 呼ぶ側に残る手段は、文字列を照合するか、header を Go で手で読み直すか、
       検査を .bgn から外して Go でやり直すか
   - 案 A (backend だけで済む): 失敗に種類と場所を持たせた型付きの error を返す。
     - 種類: assertion / `error()` / enum の範囲外 / 長さ・subrange の超過 / 入力の EOF
     - 場所: format 名と field 名 (例: `BGPHeader.marker`)
     - IO の error は wrap して `errors.Is(err, io.ErrUnexpectedEOF)` を効かせる
     - 上の Go の節の `*DecodeError{Field; Err}` の延長になる
     - 弱点: 呼ぶ側が field 名で分けると、.bgn で rename したときに対応が黙って壊れる
   - 案 B (言語仕様に入る): `error("bad type", code)` や名前を付けた検査のように、
     分類を .bgn の作者が書く。
     - 分類を決めるのが format の作者になり、spec 言語の方向に合う
     - 範囲: 構文 (assertion になる定数 field に付ける書き方も要る) → src2json →
       ebmgen → 全 backend
   - 両立案: 案 A の型に、作者が付けた code を入れる欄を最初から用意しておく。
     案 B は後から足せる

## 部分範囲の読み残し

`input = input.subrange(n)` の field を読んだ後に n バイトの中が余っていれば、decode は失敗する
(全言語で同じ)。入れ子、空の部分範囲、`[..]T` も同じ。余りを許す形式は、読む format の最後に
`rest :[..]u8` と書いて受ける。試験は `testdata/values/subrange_rest`。

## 前の field の byte 列から読む (`input = data`、rebrgen の ADR 0070)

`x :T(input = data)` は、前に読んだ `data :[n]u8` (か `[..]u8`) の byte 列を新しい入力として x を読む。
今の位置は動かず、余りは上と同じ失敗。x の中の `input.offset` と `input.align` は data の先頭を 0 として数える
(decode、encode、大きさを数える口で同じ)。x の型に直に書いた `input.offset` は、どちらの入力の位置かが未決なので断る。encode は x から `data` と n を作り直して書き、**値の `data` と n も変わる**
(利用者が入れた物は使われない)。x が n に入らなければ、値を変える前に失敗する。その後の検査で失敗した時は、
`data` と n は変わった後。大きさだけを数える口は値を変えない。n が field でない長さ (`[n * 2]u8`、`[h.n]u8`) なら
n は変えず、合わない長さは encode の失敗。作り直せない形は生成の時に断る (`lowering/from_bytes`)。

## 入力全体の先頭から数えた部分範囲 (ADR 0061)

`input = input.subrange(n, offset)` は、入力全体の offset から n バイトを読む。先頭は利用者が呼んだ decode の
始まった位置で、`input.offset` の 0 と同じ。入れ子の部分範囲の中でも入力全体から数え、親の範囲の外も読める。
`x :T(input = data)` の中では data が入力全体で、offset は data の先頭から数える (ADR 0088)。data の外は失敗。
読んでも外側の位置は動かず、次の field は offset の無い所の続きから読む (`lowering/offset_range`)。

- 負の n と offset、入力の終わりを超える物は失敗。n が 0 でも offset が入力の外なら失敗
- 読み残しは上と同じ失敗。長さが `..` なら入力全体の終わりまでで、読み残しは見ない
- 並びの中では幅が 0 (`sizeof`、長さの無い配列の終わり方)
- offset の付いた field を通って自分に戻る format は、入力を消費せず終わらないことがあるので、生成の時に断る
- encode は、その field に来たら必ず失敗する。どの field かを生成の時に stderr に出す
- decode の外の fn では使えない (入力をもう持っていない)

TS の Reader は常に buffer の全体を持つので、子の Reader を作るだけ。Go は、入口で「入力全体の at から n バイトを
返す関数」を作り、要る format にだけ `*Impl` の引数で渡す。`input = data` では、data の上に同じ関数を作る。reader の口は、読んだ byte を全部覚え、まだ読んでいない
所が要れば、そこまで少しずつ先に読む。続きの field は覚えた所から読む。そのため、渡した `io.Reader` は最後の field より
先に進んでいることがあり、戻せない (生成した `Read` の comment にも書く)。

試験は `testdata/values/subrange_offset`。

## 先読みの field (`input.peek = true`、rebrgen の ADR 0088)

`next :u8(input.peek = true)` は、decode が読んで位置を進めない field。byte が足りなければ足りない入力の失敗に
なる。encode は何も書かず、次に書く field の値が next と同じ事を、その field の前で確かめる。次の field は生成の
時に決め、決まらない形は断る (`lowering/peek`)。次の field になれるのは、幅、符号、byte の順が同じ整数
(enum を含む) か、そういう field で始まる format。

- Go の slice の口と TS は、読んだ後に位置を戻す。Go の reader の口は、読んだ byte を `io.MultiReader` で前に戻す。
- encode の検査は速さのために外せる: 入力の file の先頭の `config.<lang>.no_peek_check = true|false` →
  `--no-peek-check` → 既定 (検査する)。外すと、値が違う object から、読むと別の物になる byte 列を書く事がある。
- nast2kaitai と nast2wirespec は断る。

試験は `testdata/values/peek_field`、`testdata/refused_values.bgn`、`test/no_range_check_test.py`。

### 終わりの印までの配列と、文字列の field (rebrgen の ADR 0093)

encode は、`text :[..]T` の次の文字列が、書いた byte の中で (要素の始まる所に) 早く現れれば失敗する。data を書いた後に、書いた
byte で比べる。`magic :"PNG"` の値は、その文字列か全部 0 (入れていない) でなければ失敗する。EncodedSize は大きさだけを
数えるので、前の方は見ない。`config.<lang>.no_terminator_check` / `--no-terminator-check` と `config.<lang>.no_literal_check` /
`--no-literal-check` で 1 つずつ外せる。試験は `test/mark_in_data_test.py`。

## 何も読まない要素

長さの無い配列 (`[..]T`) の T が何も読まなければ、入力が減らず、配列が終わらない。T の長さの下限を静的に求め
(`lowering/follow` の `element_progress`)、必ず 0 なら生成の時に断る。入力によって 0 になりうる物
(`[n]u8` だけの format、`fn decode` を手で書いた format など) は、1 要素ごとに進んだことを確かめ、
進まなければ decode の失敗にする。必ず 1 ビット以上読む物には何も出さない。試験は `testdata/values/empty_elements`。

## 幅に入らない整数

encode は、field の幅に入らない整数を失敗にする (EBM 側と同じ)。mask と shift の前に、共通の
Walker (`backend/codec.hpp` の `check_width`) が field ごとに見る。長さだけを数える口も同じ所で失敗する。

- Go: 型より狭い field だけ (`u4`、`u24`、`i12`、基底が `:u4` の enum)。`u8` などは型がそのまま幅。
- TS: どの整数も。number なら整数であること (`0.5` と `NaN` を断る) も見る。
- 配列は要素ごと。`Uint8Array` は見ない。
- fn の中の `output.put(x)`: x が field そのものなら、その field と同じ検査。定数は 1 byte に入らなければ
  生成の時に断る。計算した値 (`x + 1`) は、計算の幅が決まるまで見ない。配列の要素 (`list[i]`) もまだ。

試験は `test/width_test.py`。

この検査は速さのために外せる (`backend/range_check.hpp`、名前と読む順は ebm2* と同じ)。入力の file の
先頭の `config.<lang>.no_encode_range_check = true|false` → `--no-encode-range-check` → 既定 (検査する)。
import した file の format にも効く。import した file に書いた物は効かないので知らせ、format の中など
先頭でない所に書いた物は error。外すと、入らない値は上位の bit が消えて書かれる。bit 群の mask は残るので
隣の field は変わらない。長さ、添字、期待値、assert の検査は残る。検査が有る時の encode の時間は、無い時に
比べて nast2go で 1.56 倍 (BGP UPDATE) と 1.55 倍 (OSPFv3、LSA header 50 個)、nast2ts で約 1.2 倍
(11 回の中央値。TS はばらつきが大きい)。

## 浮動小数

- field の値は数。f16 は 16 bit の型が無い言語では広い型 (Go は float32、TS は number) で持ち、読み書きで
  変換する。書く時は近い方 (真ん中は偶数) に丸める。NaN は上位 10 bit の中身を残す。
- f32 と f16 の計算は、演算ごとに f32 に丸める (TS は `Math.fround`)。浮動小数と整数を混ぜた演算と比較は
  src2json と同じく断る。
- 有限の値が無限大に丸まる時 (f16 は 65520 以上、f32 は約 3.4e38 以上) は encode の失敗。無限大と NaN は通す。
  整数の幅と同じ検査で、`no_encode_range_check` で一緒に外れ、外すと無限大を書く。Go の float32 は f32 の
  範囲の外の有限の値を持てないので、見るのは f16 だけ。
- 整数への変換 (`u8(x)`) は 0 の方向に丸める。入らない値と NaN は decode / encode の失敗。これは設定で
  外れない。Go は添字と同じく、式の前に確かめる (`check_reads`)。TS は `floatToInt()` が投げる。
  fn の中では、その fn の失敗になる (下の「失敗しうる fn」)。

- 浮動小数への変換 (`f32(x)`) は数の変換で、近い方 (真ん中は偶数) に 1 度だけ丸める。有限の
  値が無限大に丸まる時は decode / encode の失敗 (ADR 0058)。最大値に丸まる値と、無限大、NaN は失敗でない。
  `config.<lang>.native_float_cast` / `--native-float-cast` で検査と自分で丸める補助が外れ、有限の値も
  無限大になる。この時の f16(x) は f32 への変換だけで、f16 の精度には丸まらない。
  範囲を超える定数は、生成の時に断る。
- bit の読み替えは `f32.from_bits(x)` と `f.to_bits()` (f16、f64 も同じ)。x は同じ幅の符号なし整数か、その幅に
  収まる定数だけ (`bind/value_check`)。無限大をわざと入れる時は `f32.from_bits(0x7F800000)`
  (f16 は `f16.from_bits(0x7C00)`) と書く。木では typer の後に `BitCast` になる。NaN の中身は field の読み書きと同じで、
  TS では signalling NaN が quiet に変わることがある。

試験は `test/values_test.py` (`floats`、`float_arithmetic`、`float_conversion`、`float_bits`)、`test/width_test.py`、`test/no_range_check_test.py`。

## 整数の割り算 (ADR 0056)

`/` は 0 の方向に丸め、`%` の符号は左辺に合う。Go と TS (`Math.trunc`、bigint) の普通の演算がそうなので、
`native_division` は意味を変えない。除数が 0 の時と、最小値 / -1 (商が型に入らない) は decode / encode の失敗で、
設定では外れない。最小値 % -1 は 0。

共通の Walker の `check_division` が、添字の検査と同じく割る前に確かめる。0 でない定数と `sizeof` で割る時、
`b != 0 && a / b` のように先に調べてある時は出さない。定数の 0 で割る式は生成の時に断る。
fn の中では、その fn の失敗になる。

試験は `test/values_test.py` の `division`。

## input.offset

decode では利用者が呼んだ decode が始まった所から、encode ではその encode が書き始めた所からの byte 数。
入れ子の format と subrange の中でも 0 に戻さない (ADR 0038)。buffer に前からある byte は数えない。
位置は、その文に来た時の物。`input.align` と同じ仕組みで追う (Go は要る format だけ引数で渡す)。

- field の値 (`b :u8(input.offset)`) には書けない。読む側は field の後、書く側は前で比べるので位置が違う。
  `b == input.offset` と文で書く
- byte の途中 (`:u4` と `:u4` の間) と、fn の中では使えない

試験は `test/values_test.py` の `input_offset`。

## 失敗しうる fn (ADR 0057)

.bgn には何も書かず、本体から決める (`backend/codec.hpp` の `why_fails`)。`error()`、bool を返さない fn の検査、
割り算 (割る前の検査が要る物)、浮動小数からの範囲を超えうる変換、失敗しうる fn の呼び出しのどれかがあれば、
失敗しうる。bool を返す fn の検査は false を返すだけだが、その fn が失敗しうる fn を呼べば失敗しうる。
失敗は必ず呼び出し側に伝わり、decode / encode の失敗になる。.bgn の中では捕まえられない。

- Go は `(T, error)` (戻り値が無ければ `error`) を返す。呼び出しは式の前で済ませ、結果を変数で受ける。
  `&&` / `||` / 三項 / `elif` で評価しない呼び出しは、しない。loop の条件と増分は回るたびに呼ぶ
- TS は例外。呼び出し側の場所とエラーの型を引数で受けるので、decode からは `DecodeError`、encode からは
  `EncodeError` になり、`field` は呼んだ所を指す
- どの fn がなぜ失敗しうるかを、生成の時に stderr に出し、生成した fn の上の comment に書く
- 失敗を伝えられない所 (定数 `::=` など) で呼ぶと、理由を付けて断る

範囲の外の添字と、値に無い分岐の field を読む fn も失敗しうる。ただし、読みが条件で守られていて失敗しないと
分かる物 (`backend/safe_reads.hpp`) は検査せず、fn の形も変えない。守られていると分かるのは次の形:

- 添字: `for i in xs.length` の `xs[i]`、`i < xs.length` や `xs.length >= 2` などの条件 (if、`&&` / `||`、三項、
  bool を返す fn の検査) の中の、同じ綴りの添字。符号付きの添字は負かもしれないので検査する。
  条件の後で添字か配列に代入したら、守りは消える
- 分岐の field: 腕と同じ条件の中、`available(x)` の中、`match` の腕が主語の値を全部尽くし、どの腕にも field がある時

分からない物は失敗しうる側に倒す。stderr の知らせに、守られていると分かる条件の例を付ける。

分岐の field についての約束は、decode した値だけの物。手で組んだ値で腕が条件と合わない時、守られた読みは
Go では 0 になりうるが、その値の encode は腕の検査で失敗するので、間違った byte 列は出ない。

検査を出す所と、失敗しうるかを決める所は、同じ `ReadChecks` を使う。試験は `test/values_test.py` の `failing_fn`。
