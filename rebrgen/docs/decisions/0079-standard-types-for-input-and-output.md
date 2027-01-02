# 入出力の型: 公開の API は byte 列だけにし、BgnReader / BgnWriter は中に隠す

## 日付

2027-01-01

## 状態

採用 (2027-01-02)。ebm2swift、ebm2dart、ebm2kotlin、ebm2java、ebm2csharp、ebm2scala、ebm2d、ebm2nim、ebm2julia は実装した。ebm2odin は前からこの形。ebm2php はまだ変えていない。
下の「具体例」の数は、試作を int-1230c の生成物と比べた物である。実装の数は「実装」の節にある。

## 判断

| 言語 | 公開の API | 中の型 | 生成器の変更 |
| --- | --- | --- | --- |
| Swift | `decode([UInt8])` / `encode() -> [UInt8]` だけ | 標準の型。読みは `inout ArraySlice<UInt8>`、書きは `inout [UInt8]` | 中。runtime と、型の名前が出る所と、呼び出しの `&` |
| Kotlin | `decode(ByteArray, offset)` / `encode(): ByteArray` だけ | 今の class のまま。整数を読むたびに配列を作るのはやめる | 小。衝突も無くすなら、名前を file ごとにする |
| Dart | `decode(Uint8List, [offset])` / `encode()` だけ | 今の class のまま。名前を `_BgnReader` にして library の中に隠す | 小 |
| PHP | `decode(string, $offset, &$next)` / `encode(): string` だけ | 今のまま。`@internal` を付ける | ほぼ無し |

4 言語とも、標準の型 (byte 列) だけの入口は**もうある**。公開に残っているのは、中で使う `_decode(BgnReader)` と `_encode(BgnWriter)`、runtime の class である。だから決めるのは「標準の型の入口を足すか」でなく、「中の型を隠すか、標準の型に替えるか」になる。

## 実装

### Swift

- 中の関数は `_decode(_ r: inout ArraySlice<UInt8>, _ r_last: inout Int)` と `_encode(_ w: inout [UInt8])`。どちらも `fileprivate`。
- `r` は残りの入力で、`r.startIndex` がそのまま元の配列での位置になる。範囲 (`subrange`) も写さない。
- `r_last` は最後の読みが始まった位置。値の検査が失敗した時の `offset` (ADR 0074) に要る。位置を型の中に持てないので、別に渡す。
- `input = data` の中は別の配列なので、位置は 0 から始まる。error が外へ出る時に、`data` の始まりを足す (`inBytes(at:)`)。
- runtime は `BgnError` だけが public で、残りは file ごとに `fileprivate` で書く。`--no-runtime` が省くのは `BgnError` だけになった。
- 位置と不足の数は、前から `BgnError.offset` と `.needed` にある。
- 確かめた事: 21 の `.bgn` で、短い乱数の入力を format ごとに 600 個 decode し、成否、次の位置、encode の byte、error の種類、位置、
  不足の数、文が、変更前と全部同じ。

変更前を 1 とした CPU 時間の比 (交互に 5 回、中央値):

| | dns | ws | ws 64 KiB | bgp | elf |
| --- | --- | --- | --- | --- | --- |
| decode | 0.80 | 0.74 | 0.92 | 0.78 | 0.92 |
| encode | 0.80 | 0.26 | 0.05 | 0.67 | - |

### Dart

- 中の型は `_BgnReader`、`_BgnWriter`、`_Bgn` になり、library (file) の外からは見えない。file ごとに書く。
- 公開の名前は format の型と `BgnException`、`BgnErrorKind` だけ。`BgnException` は値だけを持ち、位置を後から書き込む method は
  中の subclass `_BgnFailure` に移した。
- `--runtime-import=<URI>` を足した。2 つ目の file は、1 つ目の `BgnException` を import して使う。両方を import する program で、
  例外の名前がぶつからない。付けなければ、file ごとに別の例外になる (今までと同じ)。
- 速さは変わらない (同じ測り方で 0.93〜1.06。変更前と後の範囲は、どの形式でも重なる)。

### Kotlin

- `BgnReader`、`BgnWriter`、`Bgn` と、それを引数に取る `_decode` / `_encode`、`input = data` の field は `internal` になった。
  `private` にはできない (同じ file の public な class の method の引数に出せない)。`internal` は module の中の名前の衝突を無くさない
  ので、同じ module に 2 つの生成物を置く時は今まで通り `--package` を分けるか `--no-runtime` を使う。
- 公開の入口は `decode(ByteArray, offset): Pair<T, Int>` と `encode(): ByteArray` で、前から同じ。
- 整数を読む時と書く時に、1 つごとの配列を作らない (reader と writer の配列を直に読み書きする)。
- 速さ (交互に 5 回、中央値、変更前を 1): decode dns 0.57、bgp 0.68、ws 0.88、ws 64 KiB 0.99。encode 0.95、1.14、1.00、0.99 (差は無い)。
- 利用者が直す事: `BgnReader` / `BgnWriter` を自分で作って `_decode` / `_encode` を呼んでいたら、`decode(data, offset)` と `encode()`
  にする。次の位置は `decode` の 2 つ目の値、失敗の位置と不足の数は `BgnException.offset` / `.needed`。

### Java、C#、Scala

- 公開の入口を足した。3 言語とも同じ働き: 渡した byte 列と始めの位置、返すのは終わりの位置。

  | | decode | encode |
  | --- | --- | --- |
  | Java | `int decode(byte[] data, int offset)`、`int decode(byte[] data)` | `byte[] encode()` |
  | C# | `int decode(byte[] data, int offset)`、`int decode(byte[] data)` | `byte[] encode()` |
  | Scala | `def decode(data: Array[Byte], offset: Int): Int`、`decode(data: Array[Byte])` | `def encode(): Array[Byte]` |

  wrapper の状態変数がある format では、その引数が後ろに付く。`offset` が byte 列の外なら `BgnError` (UNSPECIFIED)。
  object に読む形なので、失敗した時、object には失敗より前に読めた field が入っている。
- `BgnInput` / `BgnOutput` と、それを取る `decode` / `encode`、`input = data` の field は、Java では package の中、C# では
  `internal`、Scala では生成物の object の中 (`private[<object>]`) になった。Java と C# の stream の入口
  (`InputStream` / `OutputStream`、`System.IO.Stream`) は今まで通り (`--no-stream-io` で消せる)。
- 標準の型にしなかった理由:
  - Java / Scala の `java.nio.ByteBuffer`: 失敗の位置 (ADR 0074) に要る「一番外の入力での位置」を持てないので、包む class が残る。
    JVM では配列の上の class より速くない (Kotlin の試作の数。Java と Scala では測っていない)。
  - C# の `ReadOnlySpan<byte>`: ref struct は class の field (`input = data` と範囲の入力) にも lambda にも置けない。span を取る入口は
    配列へ写す事になる (測っていない)。
- 整数は今も 1 つずつ `byte[]` を作って読む (ebmgen が読みを `readBytes` と shift に下ろしている)。この変更では変えていない。
- 速さは変わらない (同じ codec。交互に 5 回の中央値で、Java 0.95〜1.02、C# 0.95〜1.03、Scala 0.87〜1.02)。
- 利用者が直す事: `new X.BgnInput(bytes)` を作って `decode(in)` を呼び、`in.offset` や `in.remaining()` を見ていたら、
  `int end = value.decode(bytes)` にして `bytes.length - end` を見る。`encode(new X.BgnOutput())` と `out.toBytes()` は `encode()` にする。
  同じ package (Java、Scala は object の中だけ) や assembly (C#) からは前の形も呼べるが、中の物である。
  sample_app/certview の `Der.read` / `Der.write` はこの形に直した。

### D、Nim、Julia

- 標準の型の入口は前からある (D: `const(ubyte)[]` / `ubyte[]`、Nim: `openArray[byte]` / `seq[byte]`、Julia: `AbstractVector{UInt8}` /
  `Vector{UInt8}`)。整数も配列を作らずに読んでいる。
- 「今ある値へ読む」入口を足した。3 言語とも同じ働き: 渡した byte 列と始めの位置、返すのは次の値が始まる位置。失敗した時、値には
  失敗より前に読めた field が入っている。
  - D: `size_t decodeInto(const(ubyte)[] input, size_t pos = 0)`。`decodeInto` は予約した名前に足した (`.bgn` の名前は `decodeInto_` になる)。
  - Nim: `proc decodeInto*(self: var T, data: openArray[byte], pos: int = 0): int`
  - Julia: `decode!(self::T, data, pos = firstindex(data))` (位置は Julia の添字)
- `BgnReader` / `BgnWriter` を取る format ごとの `decode` / `encode` は、D では `private` (module の中)、Nim では export しない。
  Julia には隠す手段が無い (同じ generic 関数の method) ので、文書で中の物と決めた。
- runtime の型と関数 (`BgnReader`、`bgnReader` など) は、`--runtime-module` で 2 つ目の file が使うので、module の外に見えるまま。
  runtime の先頭の comment と各言語の文書に「中の物」と書いた。
- 生成物の decode と encode の本体は変わらない (websocket、bgp、dns_packet、elf の生成物を前後で比べ、違いは可視性と足した入口と
  comment だけ)。速さは測っていない。
- 利用者が直す事は web/doc の d_output.md、nim_output.md、julia_output.md に書いた。

### Odin

- 変えていない。`Bgn_Reader` / `Bgn_Writer`、`bgn_decode_<Format>` / `bgn_encode_<Format>` は前から `@(private)` で、
  公開は `decode_<Format>([]u8)` / `encode_<Format>` / `encode_into_<Format>` だけ。

## 動機

- easy to write and read: 生成物を使う人が、自前の型を覚えずに済む。
- write once generate any language code: どの言語でも「byte 列を渡し、値と次の位置を受け取る」にそろう。
- `BgnReader` は stream ではなく、byte 列と位置の組である。名前から stream と思われやすい。

## 具体例

### 1. 必要な能力と、標準の型でできるか

| 能力 | Kotlin `ByteBuffer` | Kotlin `InputStream` | Swift `ArraySlice` | Swift `RawSpan` | Dart `ByteData` | Dart `RandomAccessFile` | PHP stream | PHP string + `&$pos` |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 位置を持つ | ○ | 読むだけ | ○ (`startIndex` が元の配列での位置) | △ (残りだけ。位置は引き算) | × (別に要る) | ○ | ○ | ○ (引数が 2 つになる) |
| `remaining()`、`[..]`、後ろに項目のある `[..]` | ○ | × (`available()` は memory の上の stream でだけ正しい) | ○ | ○ | 長さだけ | ○ | △ (`fstat`。socket では不可) | ○ |
| 位置を戻す (peek) | ○ | △ (`mark` がある時だけ) | ○ | ○ | 別に持つ位置で | ○ | △ (seek できる時だけ) | ○ |
| 長さの決まった subrange | ○ 写さない | 写して新しい stream | ○ 写さない | ○ 写さない | ○ 写さない | × (写して別の型) | 写して新しい stream | 写す |
| offset つき subrange、`input = data` | ○ | × | ○ | × (class の field に持てない。elf が作れない) | ○ | ○ (seek) | △ (seek できる時だけ) | ○ |
| 短い read | 起きない | 読み足しが要る | 起きない | 起きない | 起きない | 長さを見る | 読み足しが要る | 起きない |
| 使える所 | JVM だけ | JVM だけ | 全部 | Swift 6.2 以降 | 全部 | `dart:io` (web は不可) | 全部 | 全部 |

書く方: `ByteArrayOutputStream` (Kotlin、JVM だけ)、`[UInt8]` (Swift)、`BytesBuilder` (Dart)、string の `.=` (PHP) は、全部「伸びる、書いた長さが分かる」を満たす。`ByteBuffer` と `OutputRawSpan` は伸びないので、先に長さが要る。

- どの形でも、途中まで届いた入力の**続きから**読む事はできない。decode を始めからやり直す。
- 失敗の位置と、足りない byte 数 (ADR 0074): 今は 4 言語とも例外の文にしか無い。`BgnReader` を自分で作って渡した人だけが、失敗の後に `pos` を見られる。隠すとこれが無くなるので、ADR 0074 の種類と一緒に、例外の field で返す必要がある。

### 2. 名前の衝突 (dns.bgn と websocket.bgn の生成物を、そのまま同じ module に置いて compile)

| 形 | Kotlin | Swift | Dart (main が両方を import) | PHP |
| --- | --- | --- | --- | --- |
| 今 | 衝突 | 衝突 | `BgnException` を名指しすると衝突 | 衝突しない (`class_exists`) |
| 標準の型 + 拡張関数 | 試していない (数の helper `Bgn` と例外が残るので、衝突する見込み) | 衝突 (拡張関数も二重になる) | 試していない | 試していない |
| runtime を隠す | 不可 (`private` の型は、同じ file の class の method の引数に出せない) | **衝突しない** (`fileprivate`) | **衝突しない** (`_Bgn…`)。例外の型は残る | - |
| runtime の名前を file ごとにする | **衝突しない** | - | - | - |

標準の型に替えても、数の helper と例外の型が残るので、衝突は無くならない。効くのは「隠す」方である。Kotlin は、今ある `--package` を .bgn ごとに変えても避けられる。

例外の型は、`catch` で名指しする人のために公開のままにしたい。Dart では `import ... hide BgnException`、Swift では次のどちらかを選ぶ: 隠す (捕まえられるが、型の名前と field は使えない) か、名前を file ごとにする。

### 3. 速さ

今の生成物を script で書き換えた試作。入力は dns 45 byte、bgp 53 byte (subrange が入れ子)、websocket 17 byte と 64 KiB、elf 4 KiB (offset つき subrange。encode は今の生成器ができない)。1 回の CPU 時間の中央値を、「今」を 1 とした比で書く。変種を交互に 3〜7 回。

確かめた事: 全変種が、入力を先頭から短くした長さ (64 KiB の物は 997 byte おき、他は 1 byte おき) で、今と同じ成否と終わりの位置を返し、encode の byte も入力と同じ。`RandomAccessFile`、`InputStream`、`RawSpan` は、できない形式を除く。

| decode | dns | ws | ws 64 KiB | bgp | elf |
| --- | --- | --- | --- | --- | --- |
| Kotlin 今 (ns) | 277 | 48 | 64,954 | 507 | 127,853 |
| 　今の class、配列を作らない | 0.53 | 0.79 | 0.97 | 0.68 | 1.04 |
| 　`ByteBuffer` | 0.61 | 0.90 | 1.04 | 0.82 | 1.02 |
| 　`InputStream` | 0.83 | 1.35 | 1.42 | 1.03 | - |
| Swift 今 (ns) | 3,840 | 495 | 252,780 | 5,738 | 65,379 |
| 　今の class、配列を作らない | 0.80 | 0.97 | 1.02 | 0.87 | 0.97 |
| 　**`ArraySlice`** | 0.78 | 0.80 | 0.94 | 0.75 | 0.95 |
| 　`Data` | 0.80 | 0.84 | 0.89 | 0.77 | 1.02 |
| 　`RawSpan` | 0.78 | 0.73 | 0.94 | 0.72 | - |
| Dart 今 (ns) | 684 | 181 | 279,884 | 1,219 | 24,546 |
| 　今の class、`ByteData` で読む | 1.08 | 1.05 | 1.08 | 1.12 | 1.03 |
| 　`RandomAccessFile` | 77.5 | 48.9 | 1.11 | - | - |
| PHP 今 (ns) | 9,074 | 4,490 | 10,222,666 | 15,937 | 196,419 |
| 　今の class、`unpack` で読む | 0.95 | 0.96 | 1.00 | 0.94 | 1.04 |
| 　stream (`php://memory`) | 1.08 | 1.11 | 1.01 | 1.75 | 1.28 |
| 　string + `&$pos` | 0.92 | 1.02 | 0.96 | 0.88 | 1.02 |

| encode | dns | ws | ws 64 KiB | bgp |
| --- | --- | --- | --- | --- |
| Kotlin 今 (ns) | 123 | 32 | 129,287 | 226 |
| 　今の class、配列を作らない | 0.98 | 1.06 | 1.12 | 0.84 |
| 　`ByteArrayOutputStream` (1 byte ずつ書く) | 2.3〜2.4 | 3.0〜3.1 | 2.6 | 1.8 |
| Swift 今 (ns) | 4,857 | 1,447 | 4,913,342 | 4,570 |
| 　今の class、配列を作らない | 0.86 | 0.43 | 0.24 | 0.89 |
| 　**`[UInt8]` に直接** | 0.76〜0.79 | 0.24〜0.25 | 0.04〜0.05 | 0.72〜0.74 |
| 　`Data` | 0.89 | 0.39 | 0.16 | 0.86 |
| Dart 今 (ns) | 1,058 | 350 | 787,196 | 1,318 |
| 　`BytesBuilder` | 1.02 | 1.11 | 0.93 | 1.15 |
| PHP 今 (ns) | 14,883 | 9,166 | 29,608,833 | 15,208 |
| 　stream | 1.02 | 0.99 | 0.90 | 1.12 |
| 　string に直接 | 0.96 | 0.91 | 0.88 | 0.84 |

読み方: 1 割前後の差は、回ごとのばらつきと区別できない (他の仕事と同じ機械で測った)。Kotlin の `decode` の改善は、型でなく「1 つ読むたびの配列」を無くした分である。書く方の同じ変更は、Kotlin では効かない。

### 4. 言語ごとの理由と、失う物

- **Swift**: `ArraySlice` は必要な能力を全部持ち、subrange を写さず、速さも一番か、それに並ぶ。失う物: `_decode(BgnReader)` を直接呼ぶ使い方。`RawSpan` は速さが変わらず、試作では実験の flag (`Lifetimes`) が要り、elf を作れない。`Data` は Foundation が要る。
- **Kotlin**: `ByteBuffer` は今の class を直した物より速くなく、JVM だけになり、呼び手が変えられる状態 (`order`、`limit`) を持つ。今も `java.lang.Long` を使うので JVM 専用だが、そこは数か所で、他の対象へ広げる道を残せる。失う物は Swift と同じ。
- **Dart**: 位置を持つ標準の型は `RandomAccessFile` だけで、読むたびに OS を呼ぶので小さい形式では 50 倍以上遅い。
- **PHP**: string が既に標準の型で、複数の file も並べられる。stream は遅くなる事があり、引数に型を書けない (resource)。

stream から読みたい人には、Java と C# の生成器と同じ「全部を先に memory へ読む入口」を後から足せる (形 A)。1 つの入口が stream の終わりまで読むので、続けて届く message には向かない。今は足さない事を勧める。

### 5. 他の言語の今

| 言語 | 中で使う型 |
| --- | --- |
| Java、C# | 自前の `BgnInput` / `BgnOutput`。標準の stream は全部を先に読む追加の入口 (`--no-stream-io` で消せる) |
| Scala | 自前の `BgnInput` / `BgnOutput` |
| Python、Ruby | 標準: `BinaryIO`、`StringIO` |
| Go | 標準: `[]byte`、`io.Reader` / `io.Writer` |
| TypeScript | `{view: DataView, offset}` の object |
| Lua | string と `string.pack` |
| Elixir | 標準: binary を受け、`{:ok, 値, 残り}` を返す |
| Hike | 自前の `*ebmDecoder` / `*ebmEncoder` |
| Ada | 自前の `Bytes` と `Cursor` |

## これは X を意味しない

- stream の decode に対応する、という意味ではない。入力は今と同じく、全部 memory に置く。
- 4 言語で中の型をそろえる、という意味ではない。そろえるのは公開の形である。
- `_decode` を隠しても、失敗の情報を減らしてよい、という意味ではない。位置と不足の数は例外に移してから隠す。

## 分からない事

- `RawSpan` が macOS / iOS のどの版から動くか (手元に SDK が無い。Linux の Swift 6.4.4 だけで試した)。
- kotlinx-io の速さと使い勝手 (手元に無く、試していない)。JVM 以外の Kotlin でも使える候補だが、標準 library ではない。
- `_decode(BgnReader)` を直接呼んでいる利用者がいるか。repo の中 (試験の runner、文書、app) には見つからなかった。
- file や network から直接読む時の速さ。試作は全部 memory の上で測った。Dart の `RandomAccessFile` だけは file。

## 代替案

- **(A) 入口だけ標準の stream、中は今のまま**: 上の通り、後から足せる。衝突は残る。
- **(B) 中も標準の型**: Swift だけに勧める。他の 3 言語では速くならず、衝突も無くならない。
- **(D) 今のまま**: 動いている。ただし Swift の encode は、64 KiB の payload で約 20 倍の差がある。

## 付録: Kotlin / Java / C# / Scala を直す人へ

### 試作の書き換え (Kotlin、上の表の「今の class、配列を作らない」)

`BgnReader.uint` と `BgnWriter.uint` を次の物に替えただけである。`Reader` の `int` と `float` は `uint` を呼ぶので、
これで全部に効く。今の生成器では、`uint` が失敗の位置 (`last`) と path も扱うので、そこは残す。

```kotlin
    fun uint(n: Int, le: Boolean): Long {
        val rest = data.size - pos
        if (n > rest) {
            throw BgnException("unexpected EOF: need $n bytes but got $rest")
        }
        var v = 0L
        if (le) { for (i in n - 1 downTo 0) { v = (v shl 8) or (data[pos + i].toLong() and 0xff) } }
        else { for (i in 0 until n) { v = (v shl 8) or (data[pos + i].toLong() and 0xff) } }
        pos += n
        return v
    }

    fun uint(v: Long, n: Int, le: Boolean) {
        if (len + n > buf.size) {
            buf = buf.copyOf(maxOf(buf.size * 2, len + n))
        }
        var x = v
        for (i in 0 until n) {
            buf[len + (if (le) i else n - 1 - i)] = x.toByte()
            x = x ushr 8
        }
        len += n
    }
```

書く方の変更は encode を速くしなかった (0.84〜1.12)。読む方だけで良い。

### 測り方

1. 同じ `.ebm` から、変更前と変更後の生成器で code を作る。形式は dns、websocket、bgp、elf の 4 つ (小さい整数が多い物、
   大きい payload、入れ子の subrange、offset つきの subrange)。file ごとに package を分け、1 つの program に入れる。
2. 入力は `test/binary_data/dns_name/answer_pointer.dat`、`test/binary_data/bgp_update.dat`、
   `example/wire_data/websocket.dat`、`test/binary_data/websocket_length/extended64_65536.bin`、`gcc -g -c` で作った小さい ELF。
3. 速さの前に、結果が同じ事を見る。入力を先頭から 1 byte ずつ短くした全部の長さ (64 KiB の物は 997 byte おき) で decode し、
   成否と終わりの位置の列を変更前と比べる。encode の byte は入力と比べる。
4. 時間は 1.2 秒空回ししてから (JIT)、空回しの回数の半分を測る。時計でなく、その thread の CPU 時間を使う
   (`ThreadMXBean.currentThreadCpuTime`)。戻り値を足し合わせて印字し、呼び出しが消えないようにする。
5. 1 回の process で全部の形式を測り、変更前と変更後を交互に、順を入れ替えながら 3 回以上。中央値を比べる。
   GC の thread の時間は 4 の時計に入らない。配列を減らす変更では、実際の得は表より大きい事がある (確かめていない)。

### 気付いた事

- Kotlin の `private class` は、同じ file の public な class の method の引数に出せない
  (`exposes its private-in-file type`)。`_decode` も `private` にしても、入れ子の format が別の class の `_decode` を呼ぶので、
  compile できない。file の中だけに見せる方法は無く、`internal` は module の中の名前の衝突を無くさない。
  だから衝突を無くすには、runtime の名前を file ごとにする。
- 隠す前に、失敗の位置と不足の数を例外から取れるようにする (ADR 0074)。Reader を自分で作って `pos` を見る道が無くなるため。
- `--no-runtime` の 2 つ目の file は、1 つ目の runtime の中の関数を呼ぶ。1 つ目で `private` にした物は使えない。Swift と Dart では、
  例外の型だけを共有し、残りの runtime は file ごとに書く。同じ module に何個置いても、共有するのは例外の型だけになる。
- Java と C# と Scala は試作していない。上の数は Kotlin の物で、JVM でも同じ割合になるとは限らない。
