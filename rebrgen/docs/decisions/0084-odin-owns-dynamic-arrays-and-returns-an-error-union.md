# ebm2odin は [dynamic]T を持つ struct に読み、nil と比べられる Error を最後に返す

## 日付

2027-01-02

## 状態

案 (2027-01-02)。下の 3 つの問い (`[dynamic]T`、余り、確保の失敗の腕) は親の task が答えた。最初の生成器 (`src/ebmcg/ebm2odin`) があり、
この文書は生成器の今の形に合わせてある。「確かめた」は下の版で動かした事、「source」は `/opt/odin` の `base` / `core` を読んだ事。
使い方は `web/doc/content/docs/rebrgen/odin_output.md`。

版は `odin version` の出力のまま: `odin version dev-2026-12-nightly:709b1cf`。network が無いので、
他の版で同じかは分からない (Odin は言語の版を固定していない)。

## 判断

ebm2odin は 1 つの `.odin` を出し、**1 つの生成物を 1 つの package (directory) に置く**。`core` の小さい部分だけを使う。

```odin
package dns

Error_Kind :: enum { Short_Input, Invalid, Value, Short_Output, Unsupported }
Failure :: struct { kind: Error_Kind, path: string, what: string, offset: int, needed: int }
Error :: union { Failure, runtime.Allocator_Error }     // nil は成功

Label :: struct { length: u8, data: [dynamic]u8 }

decode_Label      :: proc(data: []u8, allocator := context.allocator) -> (v: Label, size: int, err: Error)
encode_Label      :: proc(v: ^Label, allocator := context.allocator) -> (out: []u8, err: Error)
encode_into_Label :: proc(v: ^Label, buf: []u8) -> (size: int, err: Error)
append_Label      :: proc(out: ^[dynamic]u8, v: ^Label) -> (err: Error)
destroy_Label     :: proc(v: ^Label, allocator := context.allocator)
clone_Label       :: proc(v: Label, allocator := context.allocator) -> (r: Label, err: Error)

// 利用者の code
name, size := decode_Label(packet) or_return      // 全部読み切ったかは size == len(packet)
defer destroy_Label(&name)
```

### 1. 値と memory

| 点 | 決め事 | 根拠 |
| --- | --- | --- |
| format | 普通の `struct`。field はそのまま見える。全部 0 の値が「空の値」 | 確かめた |
| 可変の配列 | **`[dynamic]T`**。自分の allocator を持つので、(1) `destroy` に allocator を渡し直さなくてよい、(2) fn や `input = data` の encode が伸ばす時と古い物を消す時に、作った人の allocator を使える。失う物: 大きさ 40 byte (`[]T` は 16)、利用者は `v.data = some_slice` と書けず `append(&v.data, ..some_slice)` になる | 大きさと append は確かめた |
| `[]T` にしない理由 | stack や他の allocator の slice を入れられるので、encode が古い `data` を消してよいか分からない | — |
| 入力を写すか | **写す**。入力の buffer を先に捨ててよく、持ち主が 1 人になる。入力を指す形は、後で option (`--borrow`、field は `[]u8`) として足す。既定にすると `input = data`、`input.map`、fn が作る byte 列だけ持ち主が違い、`destroy` が決まらない | — |
| allocator | 全部の確保は引数の `allocator` で行う。`context.temp_allocator` は生成した code の中で使わない (利用者がいつ消すか分からない)。arena を渡せば `destroy` は要らない。`^T` は allocator を持たないので、`destroy` も allocator を取る (`[dynamic]` は自分の物を使う) | 確かめた (arena、`test/odin_doc`) |
| 途中の失敗 | **局所変数** `bgn_v` に作り、`defer if err != nil { destroy(&bgn_v) }` で消してから、空の `v` を返す。戻り値 `v` に直に作ると、Odin は `defer` の前に戻り値を写すので、消した memory を指す `v` が呼んだ側に渡る (最初の版がそうだった) | 確かめた (写す順は小さい program で。今の形は、失敗の後の `v` が全部 0、残り 0、二重の解放 0) |
| 確保の失敗 | `Allocator_Error` をそのまま `Error` の腕にする。`make` と `append` の返す error を必ず見る | 確かめた (`append` は error を返し、長さは変わらない) |
| 大きい長さの嘘 | `[n]u8` は残りの入力を見てから確保する。`[n]T` は要素を 1 つずつ足す | 確かめた (壊した入力) |
| 代入の写し | Odin の代入は、固定長の配列は写し、`[]T` と `[dynamic]T` は同じ場所を指す。.bgn の代入は写しなので、中に `[dynamic]` か `^T` を持つ型の代入は、生成した `clone` を通す。後で使わない局所変数は写さずに移し (`bgn_move`)、self を変えない関数の中で読むだけの局所変数は元を見るだけにする | 確かめた (`test/array_copy` 39/39) |
| 引数の写し | Odin は大きい引数を参照で渡す。`proc(self: ^S, p: A)` に `self.d` を渡して `self.d` を変えると `p` も変わる。self か状態を変える関数は入口で `p := p` とする (中に `[dynamic]` があれば `clone`) | 確かめた (`-o:minimal` と `-o:speed` で `p` が変わり、`p := p` で直る) |

`destroy` の後の値は全部 0 にする。値を普通に代入した 2 つを両方 `destroy` すると二重の解放になる (Odin の `[dynamic]` と同じ約束)。
getter は値の中を見ているだけの物を返し、setter は渡された物を写す。setter と、値を変える encode は `context.allocator` (encode_X は引数の
`allocator`) で新しい中身を作るので、値より先に消える allocator を渡してはいけない (文書に書いた)。

### 2. 失敗

- `or_return` は、最後の値が bool か、`nil` と比べられる型でなければ compile できない。**struct の `Error` は使えない** (確かめた)。
  だから `union { Failure, ... }` にする。成功は `nil`、中身は `if f, ok := err.(Failure); ok { f.kind ... }`。
- `Failure` は ADR 0074 のまま: `kind` (5 つ)、`path` (.bgn の道)、`offset` (分からない時 -1)、`needed` (足りない byte 数、無い時 0)、
  `what` (何が起きたか。元の条件の文)。`path` と `what` は生成した定数の文字列なので、失敗の時に確保しない。
  1 つの文にする `error_text(err, allocator) -> string` を足す。
- 長さの分かる範囲 (`input.subrange(n)`、`[n]u8` からの `input = data`) の中の不足は `Invalid`。
- `core` も同じ形 (`core:encoding/cbor` の `Unmarshal_Error` は union)。多くは `#shared_nil` だが、struct の腕には nil が無いので使えない。
  そのため `Allocator_Error.None` を `Error` に入れると nil でなくなる。入れるのは `!= nil` を確かめた後だけにする (確かめた)。

### 3. 読む口と書く口

- 引数は標準の `[]u8` だけ。読み口の struct は `@(private="file")` で、公開しない。
- `decode_X` は先頭から 1 つ読み、**余りは誤りにせず**、読んだ byte 数 `size` を返す (Nim、OCaml、Elixir、D と同じ)。余りは見えるので、黙って捨てる事に
  ならない。全部読み切ったかは `size == len(data)` で見る。`decode_prefix_X` は作らない。続きが後に来る stream は、`Short_Input` ならもっと読んで最初からやり直す。
- `encode_X` は新しい `[]u8` を返す。`encode_into_X` は渡された buffer に書き、足りなければ `Short_Output`。
  `append_X` は後ろに足し、失敗したら長さを元に戻す。
- encode は全部 `v: ^X` を取る。値を変える encode (`input = data`) だけにすると、.bgn の encode の中身を直しただけで利用者の呼び方が変わるため。
- 名前は `decode_` + 型。`core` の `decode_uleb128_buffer` と同じ並び。引数で選べる `encode` `destroy` `clone` は proc group も出す
  (確かめた: proc group は引数の型で選ぶ)。`decode` は戻り値でしか違わないので group にできない。

### 4. 整数、shift、0 割り、境界

版と flag で変わる振る舞いに頼らない。正しさは、生成した code の検査だけで決まるようにする。

| 点 | Odin の振る舞い (`-o:minimal` と `-o:speed -no-bounds-check`) | 決め事 |
| --- | --- | --- |
| `+` `-` `*` の桁あふれ | 型の幅で回る。符号付きも (`max(i32) + 40` は負になる) | そのまま使う。式の中の整数は `i64` (u64 は同じ bit を持ち、比較、割り算、右 shift、float への変換は符号なしの helper)。field に入れる時に幅で切る (Nim、D、Swift と同じ規則) |
| 狭める cast | 下の bit を取る | encode の範囲の検査は生成した code が先に行う |
| 幅以上の shift | 0 (符号付きの右は符号) | そのまま使う。shift の量は符号なしの型だけなので、符号付きの量は cast する |
| `min(T) / -1` | `min(T)`、余り 0 (i8、i32、i64) | そのまま使う |
| 0 割り | 既定は trap (SIGILL で process が終わる)。`-integer-division-by-zero:zero` では 0 になる | **先に調べて `Invalid` (encode では `Value`)** を返す |
| 添字と slice の範囲 | 既定は trap。`-no-bounds-check` では外を読む | **先に調べて**失敗を返す |
| 負の長さの `make` | 既定は trap。`-no-bounds-check` では **`len` が -1 の slice が error 無しで返る** | 長さを `int` にする前に、0 以上で `max(int)` 以下かを調べる |
| union の腕 | 値 1 つで受ける `u.(T)` は、違う腕で止まる (source) | 2 つの値で受ける形か `switch` だけを使う |

u1〜u128 のうち 8 / 16 / 32 / 64 / 128 は同じ幅の型、他は入る型。64 bit を超える物は断る。
f32 / f64 は同じ名前の型、f16 は `f64` で持つ。`transmute` は signaling NaN の bit を保ち、f64 を通すと quiet になる (確かめた: `7f800001` → `7fc00001`) ので、
f32 を f64 に通さない。

試験は、既定と `-o:speed -no-bounds-check` の両方で全部通す。壊した入力でも終わり方と出力が同じ事は手元で見た (下の「測った事」)。

### 5. union、再帰、enum、名前

- **分岐の field**: Odin の `union`。名前は `<Format>_<field>_Union`、.bgn の field に名前が無ければ場所の名前 + `_Union` (ADR 0083)。
  腕の struct は場所の名前 + `_Struct` (`SnappyChunk_header_chunk_type_255_Struct`)。型と proc が 1 つの scope にあり、場所の名前が getter と同じになる事がある
  (`EnumExplicitValue_raw_p`) ので、必ず後ろに付ける。format でない腕は `Label_body_Union0`、`1`、…。union を持つ field の名前 (`bgn_field107`) は変えない。
  同じ型が 2 つある union は compile できない (確かめた: `Duplicate variant type 'u8'`) ので、腕の型が整数 1 つでも struct で包む。
  大きさは一番大きい腕で済み、どの腕も無い事は `nil`。腕の中の field は getter `Label_len(&v) -> (Maybe(T), Error)` で読み、`Label_set_len(&v, x) -> (bool, Error)` で入れる (失敗しえない物は `Error` を返さない)。場所が要る時は `Label_len_ref` (`^T`)。
  腕の選び方が条件と違う値の encode は `Value`。
- **再帰**: 自分を含む field は `^T` (無い事は `nil`)、自分の配列は `[dynamic]^T`。`destroy` と `clone` は中まで辿る。
  深い入力での stack は、他の言語と同じく制限しない。
- **enum**: `enum u8` などをそのまま使う。知らない値は cast で入り、そのまま残る。u64 の一番上の bit が立った値も、同じ値の member 2 つも書ける
  (どれも確かめた)。`switch` は `#partial` と、知らない値の腕を必ず付ける。文字列にする時は、知らない値を整数で出す。
- **名前**: 型、field、enum の member は .bgn に書いたまま (`DNS_Message` のような分け方は推測になるのでしない)。
  型、proc、定数は 1 つの scope にあり、同じ名前は compile の error (確かめた)。生成した名前 (`decode_X` など) も含めて重なりを調べ、
  2 つの名前と行を挙げて生成時の error にする (番号は付けない、ADR 0044)。大文字小文字は区別される。
  field は `len`、`int`、`string`、漢字、頭の `_` も使える (確かめた)。使えない予約語 (`map`、`in`、`context`、`proc`、`matrix` など) は後ろに `_` を付ける。
  局所変数は、`len` など生成した code が使う名前を隠さないように避ける。

### 6. 大きい固定長の配列と stack

`[N]T` は struct の中に直に入り、変数と戻り値は stack に載る。
`[262144]u8` までは compile の警告が無く、`[262145]u8` から Odin 自身が「stack overflow の恐れ」と警告する。
`-o:minimal`、stack 8 MiB の main で、decode して 1 回写す program は、2000000 byte まで動き、4194304 byte で SIGSEGV になった (確かめた)。
thread の stack は `getrlimit(.STACK)` の大きさ (source: `core/thread/thread_unix.odin`。Linux 以外と thread での実行は見ていない)。
example/ の一番大きい固定長は 3968 byte なので、**struct の中に置いたままにし、64 KiB を超える物は生成時に警告する** (ADR 0081 と同じ線)。

## 動機

- write once generate any language code: GC も例外も無く、allocator を明示する言語でも、同じ意味の decode / encode を出せる事を見る。
  C と Zig に近いが、`or_return` と `context.allocator` の習慣があり、C の生成物をそのまま呼ぶより短く書ける。
- Nim (ADR 0081) で写しの判定が要らなかった所が、Odin では要る。Elixir と Nim で分かった「flag で消える検査に頼らない」をここでも守る。

## 決まった事 (親の task の答え、2027-01-02)

1. 可変の配列は `[dynamic]T`。
2. `decode_X` は余りを `Invalid` にしない。`size` を返す 1 つの形だけにする。
3. 確保の失敗は、ADR 0074 の 5 つの種類の外の腕 (`Allocator_Error`) にする。

答えの後に変えた事: encode が全部 `^X` を取る事 (上の「読む口と書く口」)。

## 測った事 (2027-01-02、x86_64 Linux)

既定と `-o:speed -no-bounds-check` の両方で、次のどれも同じ結果。

| 見た物 | 結果 |
| --- | --- |
| `test/inputs.json` の全部 (324 の .bgn) の decode → encode。memory の残りと二重の解放も見る | 2390 入力が全部通る。6 つの .bgn は、byte に揃わない bit の書き込みなので生成の時に断る (D、Nim と同じ 6 つ) |
| 切った入力と書き換えた入力 123133 個 (317 の .bgn) | 2 つの組で終わり方、失敗の中身、出力が同じ。trap、memory の残り、二重の解放は 0。失敗の後の値は全部 0 |
| 確保を 1 回目、2 回目、… と順に失敗させる (3794 回) | 同上 |
| `test/range_short`、`test/subrange_offset`、`test/odin_doc` | 57/57、44/44、全部 |

既定の組だけで見た物: `test/array_copy` 39/39、`test/large_array` 全部。上の 2、3 行目は手元の script で、CI には入れていない。

## 確かめていない事

- 他の言語と比べた速さ、生成物の大きさ。
- Windows と macOS、wasm、32 bit (`int` が 32 bit になる)、big endian。
- CI で Odin を入れる所 (`dependency_setup.py`。image と同じ公式の tar.gz を入れる) は、まだ job で動かしていない。
- `-sanitize:address` は漏れを報告した (動く)。`-vet` を付けた時に生成物がきれいかは見ていない。

## 代替案

- **`Error` を enum だけにする** (`core:encoding/varint` の形): 場所と足りない byte 数が失われる。
- **`^Failure` を返す**: nil と比べられるが、失敗の度に確保が要り、誰が消すかも増える。
- **kind と全部の腕を持つ struct (Nim の形)**: 腕の和の大きさになり、違う腕を黙って読める。Odin の union で足りる。
- **1 つの package に何個も置けるようにする**: helper は `@(private="file")` で重ならない (確かめた) が、公開の `Error` が重なる。
  要る人が出たら、`Error` だけを共通の package に置く option を足す。

## これは X を意味しない

- 入力を写すのは「写さない形を作らない」ではない。既定でないだけで、後から option で足せる。
