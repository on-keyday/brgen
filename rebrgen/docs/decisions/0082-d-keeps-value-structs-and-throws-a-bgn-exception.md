# ebm2d は値の struct に読み、失敗を BgnException で投げ、D の Error に頼らない

## 日付

2027-01-02

## 状態

案 (2027-01-02)。既定で写す事、`--borrow-input` で要素の書き換えを error にする事、`@nogc` を後の別の ADR にする事は、親の task が良いとした (2027-01-02)。

## 判断

ebm2d は 1 つの .bgn から 1 つの `.d` (1 つの module、`module frame;`) を出す。Phobos だけを使い、生成した code は全部 `@safe`。
手元の compiler は LDC 1.43.0 (DMD の front end 2.113)。`@nogc` と betterC は最初の版では対象にしない (下の「@safe / @nogc / betterC」)。
失敗は最初から ADR 0074 の 5 つの種類と文に合わせる。符号付きの桁あふれ、代入の写し、引数の写しは、unictest のほか
test/array_copy、test/range_short、narrow_overflow.bgn で他の言語と同じになる事を見る。

| 点 | 決め事 (案) | 確かめた / 見込み |
| --- | --- | --- |
| format | `struct` (値)。field はそのまま public。`Message()` が既定の値 | 見込み |
| 整数の field | `uN` は入る幅の `ubyte` `ushort` `uint` `ulong` (u24 は `uint`)、`iN` は `byte` `short` `int` `long`。encode で幅に入るかを調べる。64 bit を超える物は断る | 見込み |
| 整数の計算 | 式の中の整数は `long` (ebm2swift、ebm2nim と同じ規則)。D の整数の `+` `-` `*` は 2 の補数で回る事が言語で決まっている (C と違い未定義でない) ので、そのまま書く。field に入れる時は幅で切る 1 つの関数 `bgnKeep!T(v)` (Nim と同じく、幅の規則をそろえる時はここだけを変える)。`/` `%` は 0 割りと `long.min / -1` が SIGFPE で落ちる (Exception でも Error でもない、確かめた) ので runtime の `bgnDiv` `bgnMod`。shift は幅以上を x86 が mask する (`1u << 41` が 512、確かめた) ので `bgnShl` `bgnShr` `bgnSar` | 確かめた (回る、SIGFPE、shift) |
| u64 | `ulong` の field、式では `long` にその bit を持つ。比較、割り算、右 shift、float への変換は符号なし (Nim と同じ 4 つの helper) | 見込み |
| 失敗 | `class BgnException : Exception` に `kind` (`BgnErrorKind.shortInput` `invalid` `value` `shortOutput` `unsupported`、ADR 0074)、`path`、`offset` (無い時 -1)、`needed` (足りない byte 数、無い時 0)。`msg` は ADR 0074 の文 (`Message.body: input ends: 5 bytes needed, 1 left`)。長さの分かる範囲の中で足りない時は `invalid` (ebm2nim と同じく、読む側が範囲の終わりかを持つ) | 確かめた (@safe で投げて受ける) |
| Error に頼らない | 添字の外は `RangeError` (Error: 捕まえる物でなく、`-boundscheck=off` で消える)。0 割りは SIGFPE。生成した code が先に調べて `BgnException` を投げる。unictest は既定と `-boundscheck=off -release` の 2 つの組で動かし、同じ結果になる事を見る (ebm2nim の danger と同じ) | 確かめた (RangeError、SIGFPE) |
| 読む口 | `static Message decode(const(ubyte)[] input, size_t pos = 0)` は値だけを返す。続けて読む版は別の名前 `static Message decodeNext(const(ubyte)[] input, ref size_t pos)` で、pos を次の位置に進める (読んだ byte 数は進んだ量。Nim の `(値, 次の位置)` に当たる)。同じ名前で `ref` の overload を並べると、変数を渡した時に D は `ref` の方を選び、`decode(data, p)` が黙って p を進めるので分ける。自前の reader (`BgnReader`) は private で公開しない | 見込み |
| 入力を指すか写すか | 既定は写す: `[n]u8` などの bytes の field は `ubyte[]` で、`input[a .. b].dup`。入力の buffer を使い回す program (stream) で、後から値が変わらないため。`--borrow-input` で入力を指す: bytes の field が `const(ubyte)[]` になり、`input[a .. b]` をそのまま入れる (写さない、大きい入力で速い)。その時、値は入力より長く使えない (GC が入力を残すので memory は壊れないが、入力を書き換えると値も変わる)。.bgn の fn が bytes の field の要素を書き換える format は、`--borrow-input` では生成の時に error にする (const の要素は書けない。黙って写すと、指すか写すかが場所で変わるため) | 見込み |
| 書く口 | `ubyte[] encode() const` と、後ろに足す `void encodeTo(ref ubyte[] buf) const`。書く先は伸びるので `shortOutput` は出ない | 見込み |
| 固定長の配列 | `ubyte[4]` (値、struct の中に入る)。値は stack に置かれるので、Nim と同じく、要素の合計が 64 KiB を超えるものは生成の時に warning を出し、その文は thread と fiber の stack も言う。試した結果 (LDC 1.43.0、x86_64 Linux、decode と encode を 1 回): `[65536]u8`、`[1048576]u8`、`[4194304]u8` は main と `core.thread.Thread` (既定の stack) では動き、`core.thread.Fiber` (既定の stack) では `[8192]u8` は動き `[65536]u8` から SIGSEGV。fiber で大きい format を読む program は fiber の stack を大きく取るか、format を heap (`new`) に置く (Nim は 4 MiB が main でも落ちた) | 確かめた |
| 長さの変わる配列 | `T[]` (GC の slice)。append は `~=` | 見込み |
| 共用体 | D の `union` は pointer を含むと `@safe` で使えず、`std.sumtype.SumType` は同じ型の腕を 2 つ持てず腕の番号で区別しにくいので、Nim と同じく `kind` と全部の腕を持つ struct。腕の読みは `kind` を調べて `BgnException` | 見込み |
| 再帰 | 自分を含む format は `T*` (`new T`)。無い事は `null` | 確かめた (`new` と `!is null` が @safe) |
| enum | `enum Kind : ubyte { text = 1 }`。名前の無い値も `cast(Kind) 7` で持てる (確かめた)。`final switch` は使わない。member は `Kind.text` で、型の名前の中にあるので format の名前と重ならない | 確かめた |
| 写しと共有 | struct の代入は field ごとの写しで、固定長の配列は写るが、slice (`T[]`) と pointer (`T*`) は共有になる。.bgn の「代入は写し」のため、`ebmcodegen/stub` の `value_copy` の `value_sharing` を VECTOR と RECURSIVE_STRUCT と PTR (と、それを持つ format) にし、写す所で runtime の `bgnCopy` (template で field をたどる深い写し、`.dup`) を呼ぶ。引数も同じ (slice は共有で渡るので、書き換える・残す時は入口で写す)。利用者が `=` で写した値は slice を共有する事を文書に書き、`bgnCopy` を公開する。生成した method は `const` にしない: `const` の値の slice と pointer は const なので、`const` にすると getter の値、field から局所変数や union に入れる値、slice を持つ引数のすべてを写す事になり、何も変えない code に写しが並ぶ (test/array_copy)。公開の `encode` / `encodeTo` だけが `const` で、中で `this` の const を外して書く method を呼ぶ (下の `@trusted` の 1 つ)。format を変える encode (StateFlow) は `bgnCopy(this)` の写しで書く | 確かめた (slice は共有、固定長は写る、array_copy 39/39) |
| 名前 | D は大文字小文字を区別する (Nim のような重なりは無い)。予約語、`init` `sizeof` `min` `max` など型と enum の property、生成した code が使う名前 (`decode` `decodeNext` `encode` `encodeTo`、`main`、`bgn` `Bgn` で始まる物など) は後ろに `_` を付ける (`body_`、D の慣わし)。`encode :u8` は field `encode_` (struct の field と method の同じ名前は D で error なので、付けないと compile できない)。`__` で始まる名前 (D が予約する) は前に `x` を付ける (`__x` は `x__x`)。付けた後に他の member と重なれば (`encode` と `encode_`)、format の member の重なりとして `check_member_names` で 2 つの名前と行を挙げて error にする (ADR 0044、番号は付けない)。ASCII でない名前はそのまま使える (確かめた。ただし D の識別子でない文字、絵文字などは未対応で compile error) | 確かめた |
| 2 つの file | module ごとに runtime を持つと、利用者が 2 つを import した時 `BgnException` が 2 つになる。Nim と同じく `--runtime-module NAME` で、2 つ目からは 1 つ目の runtime を `public import` する | 見込み |
| file の変数 | 値が compile の時に決まる定数 (`::=`) は `enum long X = ...;` (manifest constant)。module の変数は thread ごとで、D の runtime が作らなかった thread (C から作った物) からは constructor が走らず 0 に見え、利用者が書き換えられ、module constructor の循環の検査にも入るため。それ以外の format の外の field と変数 (`:=`) は module の変数で、値を入れる文と format の外の文は module の constructor (`static this()`) に置く。D の module の変数の初期値は compile の時に決まる物に限るため | 確かめた (ldc2 で compile、test/d_doc の static assert、`::=` を持つ src/test の unictest 516/516) |
| 版 | LDC 1.43.0 だけで確認 (文書にはこれだけを書く。image に dmd と gdc は無い。LDC の `ldmd2` は dmd の option を受けるが、compiler は LDC)。D の言語の機能だけを使い LDC の拡張は使わないので dmd でも通る見込みだが、確かめていない。CI は image と同じ公式の tar.xz (ldc2-1.43.0-linux-x86_64、script/sandbox/Containerfile の sha256) を入れる | 見込み |

## @safe / @nogc / betterC

- **@safe**: 全部の生成 code と runtime を `@safe` にする。pointer の計算と cast は使わない。入力の slice は境界を調べてから切る。
  `@trusted` は 1 つだけ: 公開の `encode` / `encodeTo` (`const`) が、format を変えないと StateFlow が言う書く method を呼ぶ時に `cast(T*) &this` で const を外す。書く method は値を変えないので、`immutable` の値でも壊れない。
- **@nogc**: 最初の版ではしない。`BgnException` は GC で作られ、`T[]` の値と append も GC を使う。
  `@nogc` にするには、失敗を戻り値 (`BgnResult`) にし、配列の memory を利用者から受け取る形が要り、公開の形が別物になる。
  要るなら後で option (`--nogc`: 戻り値の失敗と `--borrow-input` を前提) として別の ADR にする。
- **betterC**: 同じ理由で対象にしない (class も Exception も GC も無い)。C から使う時は ebm2c を使う。

## 動機

- D の struct は値で、固定長の配列も値なので、.bgn の値の意味にほぼそのまま合う。写しが要るのは slice と pointer だけで、
  それは既に Java や TypeScript で使っている `value_copy` の判定で決まる。
- D の slice は入力を写さずに指せる。既定を写しにし、選べるようにするのは、stream で buffer を使い回す program が多く、
  指す形は速いが、入力を書き換えると値が黙って変わるため。既定は安全な方にする。
- D の Exception は `@safe` で投げて受けられ、標準の流儀。Error (`RangeError` など) は回復する物でないので、Nim の Defect と同じく頼らない。

## 代替案

- **失敗を戻り値 (`BgnResult!T`) にする**: `@nogc` には要るが、D の普通の使い方でない。後で `--nogc` で。
- **`std.sumtype.SumType` の共用体**: 腕の型が同じ時に区別できず、腕の番号での読み書きが .bgn の getter / setter に合わない。
- **`class` の format**: 代入が共有になり、写しを全部に書く事になる。
- **既定で入力を指す**: 速いが、入力の buffer を使い回す program で値が後から変わる。

## これは X を意味しない

- `@nogc` と betterC が無理という事ではない。最初の版の公開の形を 1 つにするため。
- GDC と DMD で動かないという事ではない。確かめるのは LDC だけ。
