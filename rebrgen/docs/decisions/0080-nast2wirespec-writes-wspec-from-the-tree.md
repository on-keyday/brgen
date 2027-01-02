# nast2wirespec は nast の木から .wspec を書き、wirespec が同じ意味にできない形は断る

## 日付

2027-01-01

## 状態

書いた (2027-01-02)。backend は `src/core/nast/backends/wirespec/`、nast2kaitai と共通の物は `src/core/nast/backend/declarative.hpp`。

## 判断

1. nast2kaitai (ADR 0078) と同じく、nast の木と解析の表を直接見て、宣言の .wspec を書く。文に下ろした形 (EBM) は使わない。
2. .wspec で同じ意味にできない形は、行つきの英語の error で断る。黙って省かない。
3. wirespec 0.4.2 が黙って違う読み方をする形は書かない (下の「wirespec 0.4.2 の誤り」)。別の書き方があればそれで書き、無ければ断る。
4. wirespec が .bgn より緩い所 (encode の検査) は、wirespec の側では足せないので、書いた .wspec の頭の comment と文書に書く。
5. 正しさは `rebrgen/test/wirespec_decode/run.py` で見る: .wspec を C にし、parse した値を全部 ebm2python と比べ、serialize した byte を入力と比べる。
6. .wspec の名前が .bgn と違う時は、行の comment に .bgn の道を書く (`h_x: u8,  # h.x in the .bgn`)。検査もこれを読む。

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

| .bgn | .wspec |
| --- | --- |
| `u8..u64` `i8..i64`、`u24`、固定の endian | `u16be` `u32le` のように endian を付けて書く |
| 動的な endian、`config.endian.native` | 断る |
| 8, 16, 32, 64 bit の bit の組 | `bits[N]` の組。2 つ並ぶ時は間に `sep: bytes[0]` を置く |
| 他の幅の組、符号付き、`u40` など、条件の中で式が見る bit | 整数で読み (`x_word`)、値は `let` で取り出す |
| 分岐をまたぐ bit (QUIC の varint など) | 頭の byte を整数で読み、腕ごとに続きを読んで `let` で組み立てる。腕の終わりが byte の違う所なら断る |
| bit の順が 2 つある file | 1 つの module に両方の `bits` は書けない。1 byte の組は逆に並べて書き、残れば断る |
| 下の型の途中の値 (`u4 * 4`) | 8 / 16 / 32 / 64 bit で計算し、あふれたら `& 0xff` で回す (nast2go、nast2ts と同じ) |
| 浮動小数点 | 断る (型が無い) |
| `[n]u8`、`[..]u8` (最後) | `bytes[length: n]`、`bytes[remaining]`。式が要素を見る時は `[u8; n]` |
| `[n]T`、`[..]T` (最後) | `[T; n]`、`[T; fill]`。上限は `--max-len` (下の「配列の上限」)。個数が 32 bit を超えうるなら `require n <= 上限` も書く |
| little endian の整数の配列 | 要素 1 つの packet (`U16Le`) の配列 |
| `[..]T` の後ろに field | 断る。ただし長さの決まった範囲の中で、後ろの長さが分かる時は引き算で書く |
| `input.subrange(n)` | 幅の決まった値は `require n == 幅`。最後の field の format は `@max_len(1) v: [T; fill] within n` (ちょうど 1 つが範囲を埋める)。途中の field の format は外の packet に開き、中の長さを足して `require` で比べる。数えられなければ断る |
| `input.subrange(n, off)`、`input = data`、`input.map`、`input.align`、`input.offset` | 断る |
| `if` / `match` の腕 | 腕の field ごとに `name: if 条件 { T }`。腕の条件は `match` の値と else の否定を `and` でつなぐ |
| 条件の中の byte 列と配列 | 長さに条件を掛ける: `bytes[length: (kind == 1) * n]`。条件が偽なら空 |
| 腕ごとに同じ名前の field | nast2kaitai と同じ規則の名前 (`value_1`、`value_else`) |
| 中の format の field を式が見る (`h.x`) | その format を外の packet に開く (`h_x`) |
| enum | `enum E: u8 { ... }`。式の中の member は整数で書く。条件の中と配列では整数で読む |
| 条件だけの行、値の決まった field、`error("..")` | `require`。条件の中なら `require not (条件) or ..` |
| 文字列の定数 (magic) | 4 byte までの整数に切り、`require` |
| fn を呼ぶ式 | 呼ぶ所に式として展開。loop と代入があれば断る |
| `a ? b : c` | `(a) * b + (not (a)) * c`。どちらかの計算が失敗しうるなら断る |
| `config.type = u32` の format | 整数 1 つと `let` |
| 自前の `decode`/`encode`、state variable、format の中の代入、再帰する format | 断る |
| 名前 | C の予約語と .wspec の語には `_` を付ける。ASCII でない文字は他の nast の backend と同じ綴り |

## wirespec 0.4.2 の誤り

どれも C を動かして確かめ、`src/core/nast/backends/wirespec/probe/run.py` に置いた。上の表の書き方は、これを踏まないための物。

| 形 | 起きる事 |
| --- | --- |
| field の `match a { 1 => T, ... }` | 黙って最初の腕で読む |
| 24 bit の `bits` の組。40, 48, 56 bit も | 黙って 4 byte で読む。8 byte を要る |
| byte で終わる `bits` の組が 2 つ並ぶ | 1 つの組になり、24 bit なら上と同じ |
| `[u16le; n]` | 黙って big endian で読む |
| `u16 << 16` | C の `int` で計算する (未定義の動作) |
| 式の中の `E.A`、`h.x` | C が compile できない |
| enum の配列、C の予約語の field、再帰 | C が compile できない |
| `if c { E }` (enum)、`if c { bytes[n] }`、`if c { [T; n] }` | wirespec が panic する |
| 配列の個数 | 32 bit に切ってから上限と比べる |
| `0xffffffffffffffff` | 構文の error (i64 を超える 16 進) |

## encode

wirespec の serialize は、`require` も `if` の条件も見ない (確かめた: `a = 7` は `require a != 7` でも書け、条件に合わない腕の値も書く)。
長さの field と byte 列の長さが合わない値も、そのまま書く。.bgn の encode が断る値を書くので、これは「同じ意味」ではない。
`let` の値は見ない。`x_word` から取り出した値を変えたい時は、`x_word` の方を変える。
wirespec の文法でこれを足す方法は無いので、生成した .wspec の頭に書き、使う人に serialize の前の検査を求める。
検査は decode した値を encode するので、この違いは数に出ない。

## 配列の上限

要素の配列は C の struct の中に固定の大きさで入る。上限は既定で 256、`--max-len N` で全部の配列に付く (`@max_len(N)`)。`bytes` には上限が無い。
上限を越える入力は `ERR_CAPACITY` か `ERR_CONSTRAINT` で失敗する。配列を持つ要素の配列の大きさは掛け算で増えるので、struct が 256 MiB を
超える見積もりなら、nast2wirespec が断る。

## 検査

`rebrgen/test/wirespec_decode/run.py` (4 並列で約 35 秒)。生成した C を UBSan つきで compile し、入力ごとに

- parse した全部の値が ebm2python と同じ。名前は .wspec の comment で対応させる。
- serialize した byte が入力と同じ。
- ebm2python が断る入力は parse も失敗する。

を見る。断る format と理由は `known.json` に置き、増えても減っても失敗にする。`--changed N` は、1 つの入力から byte を変えた入力を N 個作って同じ事を見る。

unictest の runner にはしなかった。unictest は format ごとの入口 (`--root`) を setup に渡さず、断る format の入力が全部「失敗」に数えられ、値も比べない。

| 2411 入力 | |
| --- | --- |
| 期待どおり | 1262 (読んで同じ byte に戻る 827、断るべき入力を断る 435)。比べた値は 18356 |
| 値か成否が違う | 0 |
| nast2wirespec が断る | 1148 (311 の format) |
| 正しい入力を C が断る | 1 (256 を超える個数の配列がある extended_binary_module) |
| ebm2python が無く、byte だけ見た | 6 |

byte を変えた入力は約 13 万 (断らない format の 1 入力から 102 個) で見て、`[4]u8(input = input.subrange(n))` の範囲を見ない誤りが見つかり、直した。
残る違いは ebm2python が `u8 + u8` を回さない所だけ (method_clash、method_call、XzBlockHeader、failing_function)。nast2go、nast2ts、ebm2go は回す。

断る理由の多い順 (format の数): 自前の encode / decode 53、`[..]` の後ろに field 35、`input = data` 23、format の中の代入 19、再帰 16、浮動小数点 15、
`input.map` 14、fn の中の代入 13、byte の途中から始まる配列 11、あふれうる符号付きの計算 11。

ほかに `src/core/nast/test/declarative_refused_test.py` (断る文と場所、避けた書き方) と、`probe/run.py` (wirespec が変わった時に気付くため) がある。
設計の時の見込みは 848 だった。見込みで「書けない」とした範囲、分岐をまたぐ bit、24 bit の組は、上の表の書き方で多くが書けた。

## CI に入れる方法 (まだ入れていない)

wirespec は binary を配っていないので、`script/sandbox/Containerfile` と同じ commit (tag v0.4.2) を build する。依存は Cargo.lock に 224 個。
build の時間は測っていない (開発の container に外の network が無い)。結果を cache すれば、2 回目からは要らない。

- `build.yml` の「Collect the tool」で `nast2wirespec` も `nast-tool/` に入れる。
- `unictest.yaml` に `kaitai` と同じ形の job `wirespec` を足す。checkout から libc++ までと、`setup_check_deps.py ebm2python` は同じ。違う所は次だけ:

```yaml
      - name: Cache wirespec
        id: wirespec
        uses: actions/cache@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 # v6.1.0
        with:
          path: wirespec-bin
          key: wirespec-279ba456dc5e8e1595dcddf5c49acd8044b86ab5-${{ runner.os }}
      - name: Build wirespec 0.4.2
        if: steps.wirespec.outputs.cache-hit != 'true'
        run: |
          git init -q wirespec-src && cd wirespec-src
          git fetch -q --depth 1 https://github.com/wirespec-lang/wirespec 279ba456dc5e8e1595dcddf5c49acd8044b86ab5
          git checkout -q FETCH_HEAD
          cargo build --release --locked --config profile.release.strip=true --bin wirespec
          mkdir -p ../wirespec-bin && cp target/release/wirespec runtime/wirespec_runtime.h ../wirespec-bin/
      - name: Test
        run: |
          chmod -R +x tool/ rebrgen/tool/ nast-tool/
          export PATH=$(pwd)/wirespec-bin:$PATH WIRESPEC_RUNTIME=$(pwd)/wirespec-bin
          export NAST_BIN_DIR=$(pwd)/nast-tool
          export LD_LIBRARY_PATH=$NAST_BIN_DIR:$(pwd)/tool:$(pwd)/rebrgen/tool:$LD_LIBRARY_PATH
          cp ./tool/libs2j.so ./rebrgen/tool/libs2j.so
          cd rebrgen
          python test/wirespec_decode/run.py
```

crate は edition 2024 なので、cargo は 1.85 以上が要る。

## これは X を意味しない

- wirespec の state machine (`verify`) は .bgn に無いので書かない。
- checksum (`@checksum`)、ASN.1、`flags` は使わない。
- Rust の出力 (`-t rust`) は動かしていない。避けている誤りは C で確かめた物で、Rust だけの誤りは見ていない。
- C は 64 bit の `size_t` だけで動かした。

## 代替案

- field の `match` を使う: wirespec 0.4.2 が最初の腕で読むので、黙って誤った parser になる。腕ごとの `if` にする。
- `frame` を使う: tag が format の最初の field の時だけ使えるが、`if` で足りるので、形を 1 つにする。
- 書けない形を省いて書く (json2kaitai のやり方): 誤った parser を黙って作るので、しない。
