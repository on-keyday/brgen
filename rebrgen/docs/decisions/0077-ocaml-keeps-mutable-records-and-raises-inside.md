# ebm2ocaml は書き換えのできる record に読み、中では例外、外では result で失敗を返す

## 日付

2026-12-29

## 状態

提案 (2026-12-29)。

## 判断

ebm2ocaml は 1 つの `.ml` を出す (OCaml 4.14 以降。下の「版」)。標準 library だけを使う (`ocamlfind ocamlopt` で、package 無しで compile できる)。
OCaml は書き換えのできる値 (`mutable` field、`ref`) を持つので、Elixir ([[0076-elixir-rebinds-and-threads-the-state]]) のように
EBM の代入を束ね直しに変えない。EBM の文の形をそのまま書き、公開の口だけを OCaml らしい型にする。

1. **値の持ち方**
   - format は `mutable` field の record。decode は record を作ってから field を埋める (EBM の代入の順のまま)。
     公開の `create ()` が既定値の record を作る。作り終えた後に不変の record へ写す事はしない (下の「試作」)。
   - union は variant。各 arm は別の record 型 (`Arm_x of arm_x`) にする。inline record (`Arm_x of { ... }`) は
     値として取り出せず getter が返せないので使わない。どの arm も無い状態は定数 constructor `Unset`。
   - 無い事は `option`。getter は `t -> x option`、setter は値が入らない時に `false` を返す (他の言語と同じ、ADR 0072)。
   - 局所変数は、書き換わる物だけ `ref` (`let x = ref v in`)。一度しか書かない物は `let` (`ebmcodegen/stub/state_flow.hpp` で決める)。
     ocamlopt は外に漏れない `ref` を普通の変数にするので、`ref` の費用は小さい。
   - 配列: 読み終えた値は `'a array` (添字が O(1) で、利用者が `[| ... |]` で作りやすい)。byte の配列は `bytes`
     (record と同じく書き換えができ、EBM が要素に書く所 (`tmp[0] = ...`) が O(1) で済む。`string` だと 1 byte ごとに作り直しになる)。
     読む時に 1 つずつ足す loop は、runtime の `Bgn.grow` (倍々に伸ばす array。`Dynarray` は 5.2 からなので使わない) と
     `Buffer` に積み、loop の後で 1 度だけ array / bytes にする (共有の `append_buffer_spelling`)。足すたびに作り直して 2 乗にならないため。
   - 代入 `r := d` は写し (user の決定)。record と array は mutable なので、そのままでは共有になる。
     「後でどちらかが変わりうる時だけ写す」判定 (`ebmcodegen/stub/value_copy.hpp`) を使い、写す所だけ
     `Bgn.copy_bytes` / `copy_array` / `copy_deep` を呼ぶ。format と、format を含む配列は `Marshal` で深く写す
     (標準 library だけで、型ごとの copy 関数を書かずに済む。閉包を持たない値なので `Marshal` で写せる)。
     引数は関数の中で書き換わる時だけ、入口で写して `ref` にする。
   - float: OCaml の `float` は 64 bit だけ。f32 の field は `float` で持ち、読み書きで signaling NaN が quiet NaN に変わる
     (試した: `0x7f800001` → `0x7fc00001`)。ADR 0058 が Python などで許した事と同じ。`f32.from_bits` / `to_bits` は
     `Int32.float_of_bits` / `bits_of_float` (数の変換で丸める `f32(x)` とは別)。
     f16 は OCaml に無いので runtime が bit から作る (`Bgn.f16_of_bits` / `bits_of_f16`。偶数への丸め、NaN の payload と符号を保つ)。
     `f32(x)` / `f16(x)` は一番近い値に丸め、範囲の外の有限の値は失敗 (ADR 0058)。u64 / i64 から f32 / f16 へは、53 bit より下を
     1 つの sticky bit にしてから丸めるので、丸めは 1 度だけ (`Bgn.narrow_of_i64`)。
2. **整数**: 幅 62 bit 以下の符号無し、63 bit 以下の符号付きは `int`。u63 / u64 / i64 は `Int64.t`。
   - u64 の比較と除算と剰余は `Int64.unsigned_compare` / `unsigned_div` / `unsigned_rem`。
   - `int` の `+ - * << ~` は型の幅で切る (u32 なら `land 0xFFFF_FFFF`、符号付きは符号を延ばす)。
   - 負の除算は 0 方向 (OCaml の `/` と `mod` がもともと 0 方向。ADR 0056)。0 割りは `Division_by_zero` を runtime が失敗に変える。
3. **失敗**: 生成 code の中は 1 つの例外 `Bgn.Failed of Bgn.error` を `raise_notrace` で投げる (`Error` は result の
   constructor と紛らわしいので避けた)。公開の
   `decode` / `encode` だけが受け、`result` にする。`decode_exn` / `encode_exn` も出す。
   - `Bgn.error = { kind; path; message; offset; needed }`。`kind` は
     `` `Short_input | `Invalid | `Value | `Short_output | `Unsupported `` (ADR 0074 の 5 つ)。polymorphic variant なので、
     別の .bgn から作った file の kind とも同じ値で比べられる。
   - 文と道と種類は `ebmcodegen/stub` の `error_text` から。offset は読み始め / 書き始めの位置、needed は足りない byte 数 (分からない時は 0)。
   - 入力から来た長さで `String.sub` / `Array.make` / `Bytes.create` を呼ぶ前に、残りの byte 数と比べる。
     公開の decode / encode からは `Bgn.Failed` 以外の例外 (`Invalid_argument`、`Out_of_memory`、`Division_by_zero`、
     `Not_found`、`Stack_overflow`) が出ない事を試験で確かめる。何でも捕まえて隠す `with _ ->` は書かない。
     0 割りと添字の外れは、生成 code が先に検査して `Bgn.Failed` を投げる。
   - 長さの決まった subrange の中の不足は、subrange に入る所で `Short_input` を `Invalid` に変える (ADR 0074 の表)。
   - 途中の return: 関数に末尾でない return がある時だけ、`let exception Return of t in try ... with Return v -> v` で包む。
     break / continue も同じく、その loop に有る時だけ局所の例外 (`Break_N`、`Continue_N`) にする。
4. **読み書き**: 入力は `{ buf : string; mutable pos : int; limit : int }` の cursor。subrange は同じ `buf` で `limit` の違う cursor
   (複製しない)。byte 列の field は `bytes` (入力から複製する)。書く方は `Buffer.t`。
   - 公開の口: `decode : ?pos:int -> string -> (t * int, Bgn.error) result` (値と次の位置)、
     `encode : t -> (string, Bgn.error) result`、`encode_to : Buffer.t -> t -> (unit, Bgn.error) result`。
5. **型の順と名前**
   - 型は全部、型だけの再帰 module (`module rec Foo_t : sig type t = ... end = Foo_t and Bar_t : ...`) に置く。
     互いに参照する format も、定義の順を気にしなくてよい。format ごとに module が分かれるので、同じ field 名の record が
     並んでも型推論で迷わない。生成 code は field を常に module つきで書く (`this.Foo_t.len`)。
   - decode / encode などの関数は 1 つの `let rec ... and ...` に置き (互いに呼ぶ format のため)、最後に公開の module
     `module Foo = struct type t = Foo_t.t = { ... } let decode ... end` が型を再び出す。利用者は `Dns.Foo.t`、`x.Dns.Foo.len` と書く。
   - 1 つの .bgn が 1 つの compilation unit (file 名が module 名) なので、複数の .bgn から作った file を 1 つの program に
     入れても名前は重ならない。runtime も file ごとの `Bgn` module に置く。
   - 名前: module と constructor は先頭を大文字、値と field は先頭を小文字にする。予約語には `_` を足す。
     変えた後に重なる名前 (format の `foo` と `Foo`、`Foo` と `Foo_t` という 2 つの format) は生成時に見つけて `_` を足す。
     標準の module (`List`、`String`、`Buffer`、`Bytes`、`Int64`、`Dynarray` …) と同じ名前の format も避ける:
     生成 code は標準の module を常に `Stdlib.String` のように `Stdlib.` から書き、file の中の module で隠されないようにする。
   - `.mli` はまだ出さない。公開の module が型を再び書く形が interface の役をする。
   - 生成 file の頭で、使わない物の warning だけを切る (`[@@@warning "-26-27-32-33-35-37-39-69"]`)。dune の dev profile でも通すため。
     partial-match (8) などの誤りの手掛かりになる warning は切らない。

## 実装で決まった事 (2027-01-01)

- **版**: 使う標準 library の関数で一番新しいのは 4.13 の物 (`@since` を調べた)。4.14 以降とする。手元は 5.5.2、CI は Ubuntu の `ocaml` package (5.4)。
- **値の union** (共通の型の無い値を持つ EBM の union 型): variant `Bgn_t.<Format><Field>` (Rust と同じ名前の付け方。field の無い時は
  `Variant<id>`)。constructor は OCaml で同じに書ける型をまとめた `V0`、`V1` …。
- **無い事**: 自分を含む format (`RECURSIVE_STRUCT`)、`*T`、`OPTIONAL` は `option`。値の要る所で `Bgn.unwrap` が外し、`None` は `` `Invalid ``。
  decode する先が自分を含む format の field の時は、先に `Some (<fmt>__new ())` を入れてから読む。
- **公開の口**: 公開の module に getter、setter、.bgn の `fn` も .bgn の名前で入れる (中の失敗は例外のまま)。
- **関数の名前**: `<format>__<fn>`。同じ名前になる物には `_2` … を足す。
- **長さ**: `int64` の長さや位置 (u64 の subrange など) は `Bgn.size_of_u64` / `size_of_i64` で `int` にする。`int` に入らない値は
  `max_int` になり、入力が足りない失敗になる (切り捨てて 0 にしない)。
- **試験**: `test/ocaml_errors/run.py` (失敗の種類と文、乱数の入力で `Error` 以外が出ない事)、`test/ocaml_doc/run.py` (利用者向けの頁の例)。

## 試作 (OCaml 5.5.2、ocamlopt、-O 無し)

10 万個の `kind :u8, len :u16, data :[len]u8, crc :u32(little)` の decode。15 回の最小、ms。他の process が動く機械なので、
2 倍前後の差だけを見る。

| 形 | data 8 byte | data 200 byte |
| --- | --- | --- |
| A. mutable record、例外、u32 を `int`、`String.sub` | 1.7 | 2.1 |
| B. 同、`result` と `let*` で中まで返す | 3.8 | 3.3 |
| C. A の u32 を `Int64.t` に | 1.6 | 2.4 |
| D. A の byte 列を複製しない view (`{base; off; len}`) | 0.8 | 2.7 |
| A を record ごとに `try` で包む | 1.6 | 2.5 |

- 中まで `result` にすると (B) 約 2 倍遅く、全部の式 (添字、0 割り) に広がる。例外を中で、`result` を外で、にする。
  外側に `try` を 1 つ置く費用は見えない。
- u32 を `Int64.t` にしても decode はほぼ同じだが、演算の loop (1000 万回の足し算と比較) は `int` 5.1 ms、`Int64` 12.6 ms。
  `int` で 63 bit まで持てる幅は `int` にする。
- 複製しない view は小さい field で 2 倍速いが、利用者が普通の `bytes` を受け取れない。既定は複製した `bytes`、view は後で flag にする。
- 型だけの `module rec` と、`let rec ... and ...` の関数、公開 module での型の再輸出は、`-w +a-4-9-40-41-42-44-45-70 -principal` で
  warning 無しに compile できた。局所の例外による break / continue / return も同じ。

## これは X を意味しない

- 値を不変にしない、という意味ではない。利用者が受け取った record を書き換えても、次の encode がその値を書くだけ。
  不変の record を返す口は、要る事が分かってから足す。
- enum を variant にしない、という意味ではない。最初は名前の無い値も持てる `int` の定数 (`Color.red`) で、variant
  (`Red | Other of int`) は後で考える。
- stream (`in_channel`) から読む口はまだ無い。入力は全部 `string` で渡す。

## 代替案

- **Elixir と同じ束ね直し (state_flow)**: OCaml では要らない。書き換えのできる値の方が EBM の形に近く、速い。
- **中も `result`**: 上の B。遅く、全部の式の書き方が変わる。
- **全部の整数を `Int64.t`**: 間違えにくいが、演算が 2 倍以上遅く、利用者も `5L` と書く事になる。
- **field 名に format 名を前置する** (`foo_len`): 型推論は迷わないが、公開の名前が .bgn と変わる。module で分ける。
