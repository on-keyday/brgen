# ebm2julia は mutable struct に読み、失敗を BgnError で投げ、unictest は source ごとに precompile する

## 日付

2027-01-02

## 状態

案 (2027-01-02)。親の task の確認を待つ。

## 判断

ebm2julia は 1 つの .bgn から 1 つの `.jl` (1 つの `module Frame ... end`) を出す。標準 library も使わない (Base と Core だけ)。
手元の Julia は 1.13.6。format は `mutable struct`、失敗は例外 `BgnError` (ADR 0074 の 5 つの種類と文)。
生成した code は添字と長さを先に調べ、`BoundsError` などの Julia の例外と `@inbounds` に頼らない
(unictest は既定と `--check-bounds=no` の 2 つの組で動かし、同じ結果になる事を見る。ebm2nim の danger、ebm2d の release と同じ)。
unictest は 1 入力ごとに julia を起動するので、setup で生成した module を package として precompile し (pkgimage)、各入力はそれを読む。

下の「確かめた」は `rebrgen/save/julia_probe/` の手書きの probe (生成する code を真似た module) で Julia 1.13.6 で試した物。

| 点 | 決め事 (案) | 確かめた / 見込み |
| --- | --- | --- |
| format | `Base.@kwdef mutable struct Message` (field は型付き、既定の値は keyword の既定値)。`Message()` が既定の値、`Message(kind = ..., body = ...)` で作る。immutable な `struct` は field を代入できず (`setfield!` の ErrorException)、decode と setter が値を作り直す形になるので使わない。`@kwdef` の既定値は呼ぶたびに評価されるので、`UInt8[]` は値ごとに別 | 確かめた |
| 写しと共有 | `mutable struct` と `Vector` は参照なので、`=` は struct ごと共有になる (scalar の field も)。.bgn の「代入は写し」のため、`value_copy` の `value_sharing` を STRUCT、VECTOR、固定長の配列 (下) にし (ebm2java の class と同じ形)、写す所で runtime の `bgncopy` (field をたどる深い写し) を呼ぶ。利用者向けには `bgncopy` を公開し、`=` が共有である事を文書に書く (`deepcopy` でも良いが、生成した code は型の分かる `bgncopy` を使う) | 確かめた (共有、deepcopy) |
| 整数の field | `uN` は入る幅の `UInt8` `UInt16` `UInt32` `UInt64` (u24 は `UInt32`)、`iN` は `Int8` … `Int64`。encode で幅に入るかを調べ、入れる時は `x % UInt8` (切る、例外なし)。`UInt8(300)` は `InexactError` なので使わない | 確かめた |
| 整数の計算 | 式の中の整数は `Int64` (ebm2nim、ebm2d と同じ規則)。Julia の `+` `-` `*` は回る (確かめた) のでそのまま。`UInt8 + Int` は `Int64` に広がるが、`UInt8 + UInt8` は `UInt8` のまま回る (200 + 100 = 44) ので、field の値は式に入る所で `Int64(...)` にする (1 つの関数 `bgnval`)。`÷` は 0 と `typemin ÷ -1` で `DivideError` なので runtime の `bgndiv` `bgnmod` (`%` は C と同じ剰余)。shift は幅以上で 0 (符号付きの `>>` は -1) で mask はしないが、負の数は逆向きに shift する (`16 << -3` は 2) ので `bgnshl` `bgnshr` `bgnsar` (ebm2d と同じ規則) | 確かめた |
| u64 | `UInt64` の field、式では `Int64` にその bit を持つ (`reinterpret`)。比較、割り算、右 shift、float への変換は符号なしの helper (Nim、D と同じ 4 つ) | 見込み |
| 浮動小数点 | f16 は `Float16` (Julia に有る)、f32 は `Float32`、f64 は `Float64`。bit は `reinterpret`。f32 の signaling NaN の bit は残る | 確かめた |
| 失敗 | `struct BgnError <: Exception` に `kind::BgnErrorKind` (`@enum`: `shortInput` `invalid` `value` `shortOutput` `unsupported`)、`msg`、`path`、`offset` (無い時 -1)、`needed` (無い時 0)。`Base.showerror` は `msg` を出す。長さの分かる範囲の中で足りない時は `invalid` (reader が範囲の終わりかを持つ、ebm2nim と同じ) | 確かめた (投げて受ける、kind と msg) |
| 読む口 | `decode(Message, data, pos = firstindex(data))` は `(value, 次の位置)`。`data` は `AbstractVector{UInt8}` (`Vector`、`view` の `SubArray`、`codeunits(s)`)。reader は入力の型で parametric (`BgnReader{A}`) なので、型ごとに compile されて遅くならない (500000 個の u16 で `Vector` 0.9 ms、`SubArray` 0.7 ms、`SubArray` の初回は compile で 88 ms)。`pos` と次の位置は Julia の添字 (1 始まり、`data[pos:end]` にそのまま使える)。`BgnError.offset` は ADR 0074 どおり入力の先頭からの byte 数 (0 始まり) で、ここだけ数え方が違う (下の「問い」) | 確かめた (速さ、型の安定) |
| 書く口 | `encode(value)::Vector{UInt8}` と、後ろに足す `encode!(buf::Vector{UInt8}, value)` (Julia の慣わしで書き換える関数は `!`)。`shortOutput` は出ない | 見込み |
| IO | `Base.read(io, Message)` / `Base.write(io, value)` は最初の版では作らない。失敗した時に読んだ byte を io に戻せず、`shortInput` で続きを待つ形 (ADR 0074) と合わないため。利用者は `read(io)` や自分の buffer で bytes にして `decode` を呼ぶ (ebm2nim の `feed` と同じ例を文書に書く)。`write(io, encode(v))` は 1 行で書ける | 見込み |
| 添字 | 生成した code の添字 (EBM は 0 始まり) は `a[firstindex(a) + i]` と書き、先に `0 <= i < length(a)` を調べて `BgnError`。`--check-bounds=no` では `v[5]` が例外でなく何かの値を返した (確かめた) ので、Julia の `BoundsError` には頼らない。`@inbounds` は使わない (自分で調べた後なので付けても良いが、速さを測ってからにする) | 確かめた |
| 固定長の配列 | `Vector{T}` (長さは encode で調べ、既定の値は `zeros` の長さ N)。`NTuple{N,T}` は要素を代入できず、大きい N で compile が重いので使わない。heap に置くので D や Nim の stack の問題は無い | 見込み |
| 長さの変わる配列 | `Vector{T}`。append は `push!` | 見込み |
| enum | `@enum` は名前の無い値を持てない (`Kind(7)` が `ArgumentError`、確かめた) ので、`struct Kind; value::UInt8; end` と定数 `Kind_text = Kind(1)` (isbits の値)。`==` と `Base.show` (名前があれば名前) を書く。Julia には型の中の名前空間が無いので、member は `<Enum>_<member>` (ebm2nim と同じ) | 確かめた (`@enum` の失敗) |
| 共用体 | Julia の `Union{A,B}` の field は型が不安定で、同じ型の腕を区別できないので、ebm2nim、ebm2d と同じく `kind` と全部の腕 (具体的な型) を持つ mutable struct。腕の読みは `kind` を調べて `BgnError` | 見込み |
| 条件の中の field | getter は module の関数 `a(m)` (export しない) で、無い時は `nothing` (`Union{Nothing,T}`、小さい Union は Julia が速く扱う)、setter は `set_a!(m, x)::Bool` | 見込み |
| 再帰 | `mutable struct` は参照なので、自分を含む format の field はそのまま `Union{Nothing,Chain}` (無い事は `nothing`)。pointer の型は要らない。Julia には型の前方宣言が無く、型は field に使う前に定義する (型は持つ型の後に並べる)。互いに持つ format (union の腕の format が外の format を持つ時も) は、再帰に使われる format を `abstract type BgnAnyChain end` の subtype にし、型の定義の中の別の format の field だけ `Union{Nothing,BgnAnyChain}` にする (関数の引数と変数は具体的な型のまま) | 確かめた |
| 型の安定 | decode は入力の型ごとに型が決まる (`@code_warntype decode(Message, ::Vector{UInt8}, ::Int)` の Body が `Tuple{Message, Int64}`、`Any` 無し)。field は全部具体的な型にし、`Union` は `Nothing` との 2 つだけ | 確かめた (手書きの形で) |
| 名前 | 予約語 (`begin` `end` `function` `struct` `mutable` `type` `module` `baremodule` `quote` `macro` `do` `let` `local` `global` `const` `abstract` `primitive` `where` `isa` `in` `outer` `true` `false` など) と、生成した code が使う名前 (`decode` `encode` `encode!` `bgn` で始まる物) は後ろに `_`。`var"end"` でも書けるが、利用者が読み書きしにくいので使わない。重なりは ADR 0044 どおり error。Unicode の名前はそのまま使える (絵文字も識別子になる、確かめた)。**module の中で Base の名前を定義すると、それより前の呼び出しもその module の物になる** (module の中で `length(x) = 3` を定義すると、`length([1])` が 3 を返した) ので、生成した code は Base と Core の名前を必ず修飾して書く (`Base.length`、`Core.UInt8`)。こうすると format の名前が `String` や `Vector` でも、fn の名前が `length` でも壊れない。何も `export` しない (利用者は `Frame.decode`) | 確かめた |
| 2 つの file | module ごとに runtime を持つと `BgnError` が 2 つになるので、ebm2nim、ebm2d と同じく `--runtime-module NAME` で、2 つ目からは 1 つ目の module の runtime を `using` する | 見込み |
| 版 | Julia 1.13.6 で確かめる (image の物)。使う機能は 1.9 以降 (pkgimage) の範囲の見込みだが、確かめるのは 1.13.6 だけ。CI は公式の tar.gz を sha256 で確かめて入れる | 見込み |

## unictest と起動の時間

測った物 (Julia 1.13.6、この container、1 入力を decode して encode):

| 形 | 時間 |
| --- | --- |
| `julia -e 'println(1)'` だけ | 0.55 s |
| 小さい module (1 format) を `include` して 1 入力 | 1.0 s (load 0.36 s、初回の decode の compile 0.13 s、encode 0.05 s) |
| 同じ物を package にして precompile 済み (pkgimage) | 0.21 s (load 0.003 s) |
| 200 format、10000 行の module の precompile | 12 s (1 回だけ、cache 12 MB) |
| その precompile 済みの module で 1 入力 | 0.26 s |
| 同じ module を毎回 `include` (precompile の文を実行する) | 16.7 s |
| julia 1 process の memory | 約 160 MB |

- unictest の setup (source ごとに 1 回) で、生成した `.jl` を `Frame/src/Frame.jl` とする package と、harness の package (`Harness`、各 format の decode と encode を `precompile` する文を持つ) を作り、`JULIA_DEPOT_PATH` を build dir の下にして precompile する。各入力は `julia --startup-file=no main.jl` で 0.2〜0.3 s。
- precompile の文は harness が書く (生成した code には入れない。利用者の module の compile を重くしないため)。
- 1 source の全部の入力を 1 process で読む形は、unictest の runner の形 (1 入力 1 command) を変える事になるので取らない。pkgimage で 1 入力 0.2 s なら要らない見込み。
- 全件の見込み: 約 650 source × 2 組の precompile (平均 2〜4 s) と 約 4800 入力 × 0.25 s を並列 2 で 40 分前後。CI は 3 つに分ける。

## 親の task の答え (2027-01-02)

1. `pos` と次の位置は Julia の添字 (1 始まり)。`BgnError.offset` は他の言語と同じ 0 始まりの byte 数で、field の説明と文書の表に「`data[offset + 1]`」と書く。
2. getter は関数 (`getproperty` は型の安定と、普通の field との区別を崩す)。生成した関数 (`decode` `encode` `encode!`、getter、setter、.bgn の `fn`) は全部その module の物で、何も `export` しない。
   .bgn の名前が Base の関数と同じ時 (`length` など) に export すると、利用者の `using .Frame` で曖昧になるため。利用者は `Frame.decode(Frame.Message, data)` と書き、要れば `using .Frame: Message` で型だけを取り込む。文書に書く。

## 値の比べ方と enum

- enum は `struct Kind; value::UInt8; end` (isbits の struct なので `==` と `hash` は値で比べる)。定数 `Kind_text` との比較 (`m.kind == Kind_text`)、`Int(k)` と `Integer(k)` (`Base.Int(k::Kind)` を定義)、`Kind(7)` (知らない値)、`Base.show` (名前があれば `Kind_text`、無ければ `Kind(7)`) を書く。
- `mutable struct` の `==` は既定で同じ object かどうか (`===`) なので、生成した format と共用体の struct には field ごとに比べる `Base.:(==)` と、それに合う `Base.hash` を定義する (利用者と試験が「同じ値か」を期待する。`Dict` の key にも使えるが、値を変えると hash が変わる事を文書に書く)。float の field は `==` (NaN は等しくない、ebm2d と同じ) で比べる。

## 動機

- Julia の `mutable struct` と `Vector` は参照で、.bgn の値の意味とは逆だが、ebm2java の class と同じ形で、写す所は既にある `value_copy` の判定で決まる。immutable な struct は field を書けず、decode と setter に合わない。
- 型の安定した code (field が具体的な型、reader が入力の型で parametric) にすれば、Julia は C に近い速さで読む。`AbstractVector{UInt8}` で `view` や `codeunits` を写さずに渡せる。
- 起動と JIT が遅い言語なので、試験の回し方を先に決めないと unictest が回らない。pkgimage で 1 入力 0.2 s にできる事を測った。

## 代替案

- **immutable な `struct` と作り直し**: 値の意味は合うが、setter と decode が毎回 struct を作り直し、`Vector` の field は結局共有になる。
- **`@enum`**: 名前の無い値を持てない。
- **`Union{A,B}` の共用体**: 腕の型が同じ時に区別できず、型が不安定になる。
- **1 source を 1 process (入力の一覧を渡す)**: 速いが unictest の runner の形を変える。pkgimage で足りる見込み。
- **`@inbounds` を付ける**: 自分で調べた後なので安全だが、速さの差を測ってから決める。
