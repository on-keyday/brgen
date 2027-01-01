# nast2wirespec は nast の木から .wspec を書き、wirespec が同じ意味にできない形は断る

## 日付

2027-01-01

## 状態

案 (設計だけ。code は `src/core/nast/backends/wirespec/probe/` の試しだけ)。進めるかどうかは下の「数」で決める。

## 判断 (案)

1. nast2kaitai (ADR 0078) と同じく、nast の木と解析の表を直接見て、宣言の .wspec を書く。文に下ろした形 (EBM) は使わない。
2. .wspec で同じ意味にできない形は、行つきの英語の error で断る。黙って省かない。
3. wirespec が .bgn より緩い所 (encode の検査) は、wirespec の側では足せないので、書いた .wspec の頭の comment と文書に書く。
4. 正しさは unictest で測る: .wspec を `wirespec compile -t c` で C にし、parse して serialize した byte を unictest が入力と比べる
   (他の生成器と同じ往復)。失敗すべき入力は parse が失敗する事を見る。

## wirespec (image の物)

確かめた事 (`wirespec --help`、`/opt/wirespec` の source と README、probe):

- 版は 0.4.2 (`/usr/local/bin/wirespec`、source は `/opt/wirespec`)。Rust で書かれた compiler。
- `wirespec check x.wspec`: 構文と型の検査だけ。`wirespec compile x.wspec -t c|rust -o dir`: C (`.h` と `.c`) か Rust の parser と serializer を書く。
  `--fuzz` は libFuzzer の harness (C だけ)。`wirespec verify`: state machine を TLA+ にして model check する (.bgn には対応する物が無い)。
  .wspec をそのまま decode する道具は無い。値を見るには生成した C を compile して動かす。
- C の口: `<module>_<packet>_parse(buf, len, &out, &consumed)`、`_serialize(&val, buf, cap, &written)`、`_serialized_len(&val)`。
  結果は `wirespec_result_t` (`OK`、`ERR_SHORT_BUFFER`、`ERR_CONSTRAINT`、`ERR_TRAILING_DATA`、`ERR_CAPACITY` など)。
  memory を取らない: byte 列は入力を指す `{ptr, len}`、要素の配列は struct の中の固定の大きさ (既定 256、`@max_len(N)` で変える)。
- 文法 (`crates/wirespec-syntax/src/parser.rs`):
  - 頭: `module a.b`、`@endian big|little`、`import`。
  - 宣言: `packet Name { field, ... }`、`frame Name = match tag: T { 1 => A { ... }, 2..=4 => B { ... }, _ => C { ... } }`、
    `capsule Name { 頭の field, payload: match tag within len { ... } }`、`enum E: u8 { A = 1 }`、`flags`、`const`、
    `type V = varint { ... }` と `type V = { prefix: bits[2], value: match prefix { ... } }` (QUIC の varint の形)、`state machine`、`static_assert`。
  - field の型: `u8 u16 u24 u32 u64 i8 i16 i32 i64` と `u16le` `i32be` などの endian 付き、`bool`、`bit`、`bits[N]`、`bytes[N]`、
    `bytes[length: e]`、`bytes[remaining]`、`bytes[length_or_remaining: e]`、`[T; e]`、`[T; fill]`、`[T; fill] within e`、
    `if cond { T }`、`match f { 1 => T, ... }`、他の packet / frame / enum の名前。
  - field の並びの中: `let x: T = e` (計算した値)、`require e` (検査)。annotation: `@max_len(N)`、`@checksum(...)`。
  - 式: 算術、bit 演算、比較、`and` `or` `not` (`&&` は無い)、`??`、`x.y`、`x[i]`、`x[a..b]`。関数の呼び出しは無い。
  - 名前は ASCII だけ。

## .bgn の形と .wspec

「確かめた」は probe (`src/core/nast/backends/wirespec/probe/run.py`) で wirespec 0.4.2 の C を動かした事。「見込み」は文法と source から。

| .bgn | .wspec | | |
| --- | --- | --- | --- |
| `u8..u64` `i8..i64`、`u24` | `u8`..`i64`、`u24` | 同じ意味 | 確かめた |
| endian の固定の切り替え (`input.endian = ...` を定数で) | field ごとに `u16le` / `u32be` | 同じ意味 | 確かめた |
| 動的な endian | — | 書けない | 見込み (文法に無い) |
| bit field、big endian (上の bit から) | `bits[N]` の組。`@endian big` の時は上の bit から | 同じ意味 | 確かめた |
| bit field、下の bit から | `@endian little` の module の `bits[N]`。big の値は `u16be` で書く | 同じ意味 | 8 bit の組だけ確かめた |
| bit の組が 8, 16, 32, 64 bit | そのまま | 同じ意味 | 確かめた |
| bit の組が 24, 40, 48, 56 bit | — | 書けない。wirespec 0.4.2 は 24 bit の組を 4 byte で読み、40 bit の組は 8 byte を要る (誤り) | 確かめた |
| byte の境で終わらない bit の組 | — | 書けない (wirespec の error) | 確かめた |
| bit の組が `if` / `match` をまたぐ | — | 書けない。ただし QUIC の varint の形 (頭の bits と、腕が 1 つの bits の match) は `type V = { prefix: bits[2], value: match prefix {...} }` で書ける見込み | 見込み |
| 幅が 8 の倍数でない符号付き、`u40` `u48` `i24` など | — | 書けない (型が無く、`bits[40]` は上の誤り) | 確かめた |
| `f16` `f32` `f64` | — | 書けない (型が無い) | 確かめた |
| `[n]u8`、`[..]u8` (最後) | `bytes[n]`、`bytes[remaining]` | 同じ意味 | 確かめた |
| `[n]T`、`[..]T` (最後) | `[T; n]`、`[T; fill]`。要素は既定で 256 まで、超えると `ERR_CAPACITY` | 上限を越える入力だけ違う。`@max_len` を付ける (下の「配列の上限」) | 確かめた |
| `[..]T` の後ろに field | — | 書けない (wirespec の error: remaining は最後だけ) | 確かめた |
| `input.subrange(n)` の format | — | 書けない。`[T; fill] within n` は最後の field だけで、1 つの値を範囲で読む形が無い。capsule は頭の field と payload の match の形だけ | 確かめた (within) |
| `input.subrange(n, off)`、`input = data`、`input.map` | — | 書けない | 見込み |
| `if` / `match` の腕 | 腕の field ごとに `name: if 条件 { T }`。腕の条件は `match` の値と else の否定を `and` でつなぐ | 同じ意味 | 確かめた (packet の腕、整数の腕、腕の中の条件) |
| field の `match` (`b: match a { 1 => T, ... }`) | 使わない | wirespec 0.4.2 の C と Rust は腕を見ず、最初の腕で読む (誤り。varint の型の中だけ動く) | 確かめた |
| 腕ごとに同じ名前の field | 名前を変える (nast2kaitai の「腕の名前」と同じ規則) | wirespec は同じ名前を受けるが、C が compile できない | 確かめた |
| enum | `enum E: u8 { ... }`。知らない値も持つ | 同じ意味 | 確かめた |
| 式の中の enum の member | 整数の値で書く | wirespec 0.4.2 の C は `E.A` を field と取り違える (誤り) | 確かめた |
| 条件だけの行 (assert)、`u8(1)` のような値の決まった field | `require` | decode は同じ。encode は検査しない (下の「encode」) | 確かめた |
| 文字列の定数 (magic) | 幅の合う整数に切り、`require` | 同じ意味 | 確かめた (require)。bytes と整数を比べる `require` は wirespec が受けるが C が compile できない |
| `error("..")` | `require not (その経路の条件)` | decode は同じ | 見込み |
| 1 つの式で終わる fn を呼ぶ式 | 呼ぶ所に式として展開 | 同じ意味 | 見込み |
| fn の中の loop と代入、自前の `decode`/`encode`、state variable、format の中の代入 | — | 書けない (wirespec に手続きが無い) | 見込み |
| 再帰する format | — | 書けない。wirespec は受けるが、C も Rust も大きさの決まらない型になり compile できない | 確かめた |
| 名前 | ASCII でない文字は書き換える (書き換えの規則は未定)。field の名前は予約語でも parser が受けるが、packet や enum の名前の予約語は書き換える | | ASCII でない名前が構文の error になる事だけ確かめた |

## encode

wirespec の serialize は、`require` も `if` の条件も見ない (確かめた: `a = 7` は `require a != 7` でも書け、条件に合わない腕の値も書く)。
長さの field と byte 列の長さが合わない値も、そのまま書く。.bgn の encode が断る値を書くので、これは「同じ意味」ではない。
wirespec の文法でこれを足す方法は無いので、生成した .wspec の頭に書き、使う人に serialize の前の検査を求める。
unictest は decode した値を encode するので、この違いは数に出ない。

## 配列の上限

要素の配列は struct の中に固定の大きさで入る。上限を大きくすると、配列を持つ要素の配列の大きさは掛け算で増える。
既定は wirespec の 256 のままにし、`--max-len N` (全部の配列) で変えられるようにする案。上限を越える入力は
`ERR_CAPACITY` で失敗するので、unictest では「.bgn は読めるのに wirespec は読めない」入力として数に出る。

## 測り方

- 値まで比べられる: 生成した C を compile して parse と serialize を動かせる。unictest の runner (`nast2go` と同じ
  `script/unictest_setup.py` の形) にし、他の生成器と同じく「decode して encode した byte が入力と同じ」「失敗すべき入力は失敗する」を見る。
  C の compiler (cc) と wirespec のほかは要らない。
- 書けない形は `known.json` (format ごとの断る理由) に置き、増えても減っても失敗にする (nast2kaitai と同じ)。
- probe (`run.py`) は wirespec が変わった時に気付くための物。

## 数 (見込み)

`src/core/nast/backends/wirespec/probe/estimate.py` が、src2json の木から、上の表の「書けない」に当たる形を数えた。
nast2wirespec を作って数えた物ではない。unictest の 2288 入力 (721 の入口、318 の source) のうち:

| | 入力 |
| --- | --- |
| 書けない形を含まない (書ける見込み) | 848 (330 の入口、136 の source、うち example/ の source は 55)。失敗すべき入力を約 290 含む |
| 書けない形を含む | 1440 |

書けない理由 (1 つの入力に複数ありうる。括弧はそれが唯一の理由の入力):

| 理由 | 入力 |
| --- | --- |
| 展開できない fn の呼び出し | 332 (132) |
| `[..]` の後ろに field | 297 (80) |
| `input.subrange` | 280 (157) |
| 自前の encode / decode | 249 (88) |
| bit の組が条件をまたぐ | 193 (5) |
| state variable | 189 (7) |
| format の中の代入 | 150 (2) |
| 浮動小数点 | 112 (37) |
| 再帰 | 80 (14) |
| bit の順の設定 (下の bit から、確かめていない) | 70 (17) |
| 配列の配列 (確かめていない) | 63 (37) |
| 24, 40, 48, 56 bit の組や整数 | 約 90 (約 40) |
| 64 bit を超える bit の組 (byte に揃わない並び) | 約 60 (約 15) |

nast2kaitai は同じ入力で 1707 を読める。wirespec は手続きも範囲の読みも無いので、これより大きく増やす道は見えない。
`input.subrange` の一部 (最後の field の `[T; fill] within n`)、QUIC の varint の形、bit の順の設定を足しても、増えるのは多くて 100 前後の見込み。

## これは X を意味しない

- wirespec の state machine (`verify`) は .bgn に無いので書かない。
- checksum (`@checksum`)、ASN.1、`flags` は使わない。
- Rust の出力 (`-t rust`) は動かしていない。生成した code を見た限り、配列の上限 (`[T; 256]`) と再帰 (大きさの決まらない型) は C と同じ。

## 代替案

- field の `match` を使う: wirespec 0.4.2 が最初の腕で読むので、黙って誤った parser になる。腕ごとの `if` にする。
- `frame` を使う: tag が format の最初の field の時だけ使えるが、`if` で足りるので、形を 1 つにする。
- 書けない形を省いて書く (json2kaitai のやり方): 誤った parser を黙って作るので、しない。
