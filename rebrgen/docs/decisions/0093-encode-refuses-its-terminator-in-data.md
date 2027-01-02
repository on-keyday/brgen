# encode は、終わりの印を中に持つ配列と、.bgn と違う文字列の field を断る

## 日付

2027-01-02

## 判断

1. **終わりの印までの配列** (`text :[..]u8` の次に `:"\0"`): decode がそこより前で止まる byte 列になる値なら、encode は
   失敗する。印が data の中に有る時だけでなく、data の最後と印の先頭が合わさって早く印になる時も断る
   (印 `"abab"`、data `"ab"` は `ababab` になり、decode は data を空と読む)。
2. **名前のある文字列の field** (`magic :"PNG"`): 値が .bgn の文字列と違えば、encode は失敗する。文面と種類は数の field
   (`magic :u8(3)`) と同じ。**全部 0 の値は「入れていない」とみなし、.bgn の文字列を書く。**

どちらも既定で有効で、1 つずつ切れる。

| 検査 | option | .bgn | 切った時に保証されない事 |
| --- | --- | --- | --- |
| 1 (`TERMINATOR_IN_DATA`) | `--no-terminator-check` | `config.<lang>.no_terminator_check = true` | encode した byte 列を decode しても元の値に戻らない。短い data を読み、残りを次の field として読む |
| 2 (`LITERAL_VALUE`) | `--no-literal-check` | `config.<lang>.no_literal_check = true` | field に入れた値は捨てられ、.bgn の文字列が書かれる |

検査は ebmgen の 1 か所 (`convert/terminator.cpp`) が LENGTH_CHECK で包んで置く。C、Go、Rust、Python、TypeScript は、byte の
配列ではその言語の探索 (memchr、`bytes.IndexByte` / `bytes.Contains`、`contains` / `windows`、`in`、`includes` / `indexOf`) を使い、
他の言語は生成した loop で見る。nast2go と nast2ts も同じ 2 つを持つ。`encode_without_checks` (ADR 0087) はどちらも見ない。

## 動機

encode が成功したのに decode すると別の物になる、という穴が全言語に有った。`41 00` を `\0` で終わる text に入れると、decode
は `41` を読み、残りの byte を次の field として読む。CR LF で終わる header なら、利用者の値で行を足せる (header injection) 形で、
前からの文書 (language.md) も「検証するべき」と書いていた。

## 迷った所

- **全部 0 を「入れていない」にする。** 文字列の field は、数の field と違って、どの言語でも 0 の並びで始まる (初期値の
  ADR 0088 は数だけ)。違う値を全部断ると、object を 0 から作る利用者は全員 magic を書き足す事になる。比べたのは
  (a) 初期値を全言語に持たせる、(b) 0 を許す。(a) は 26 の生成器を変え、C や Go の `T{}` には効かない。(b) は 1 か所で済み、
  今動いている code がそのまま動く。**全部 0 の値は error にならず、.bgn の文字列が書かれる。**
  数の field では 0 も他の値と同じに断る。18 の言語では数の field に初期値が有り (ADR 0088)、入れ忘れで 0 になる事が無い。0 は数としては普通の値だが、文字列の印が全部 0 の
  byte に「間違えて」なる事はまず無いため。
- **要素が byte でない配列** は、decode と同じく要素の始まる所だけで比べる。要素の途中に印と同じ byte が有っても良い。
- **要素の始まりの byte が分からない形** は、ebmgen が警告を出し、分かる分だけ見る。要素が自分の `fn encode` を持つ時
  (http.bgn の Field)、自分自身を含む時 (cbor.bgn の Pair) など。断ると example/ の 3 つの .bgn (http、avro、cbor) が使えなく
  なる。該当する場所の一覧は `test/terminator_warning/known.txt` に有り、増えると試験が落ちる。nast は書いた byte を見るので、
  この穴は無い。宿題: 要素を一度 buffer に書く形が既に有る経路だけでも、ebmgen で nast の様に書いた後の byte を見る。
- **input.map の付いた配列** は、変換の後の byte で比べる。decode が見るのはそちらなので。

## 速さ

encode 1 回の時間 (ns)、検査なし (`--no-terminator-check`) → 検査あり。format は `text :[..]u8` と印だけで、data の複製の
他に仕事が無い、検査が最も目立つ形。50 回 (TypeScript は 80 回、1 byte の印の 65536 byte だけは別に測った 160 回) のうち最も速い 1 回。他の仕事が動いている機械で測った。

| 印 | data | C | Go | Rust | Python | TypeScript |
|---|---:|---:|---:|---:|---:|---:|
| `"\0"` | 8 | 4.8 → 7.1 | 2.4 → 6.4 | 3.6 → 7.2 | 277 → 292 | 341 → 361 |
| | 1024 | 13 → 17 | 11 → 23 | 9.6 → 57 | 315 → 345 | 344 → 595 |
| | 65536 | 949 → 1423 | 942 → 1587 | 948 → 4068 | 2505 → 3008 | 1387 → 16497 |
| `"\r\n"` | 8 | 4.8 → 7.4 | 2.5 → 11 | 3.3 → 4.8 | 297 → 477 | 344 → 360 |
| | 1024 | 13 → 17 | 9.9 → 26 | 9.7 → 248 | 323 → 1245 | 364 → 611 |
| | 65536 | 955 → 1425 | 943 → 1710 | 948 → 15790 | 2494 → 51380 | 1265 → 16600 |
| `"\r\n"`、data が全部 `\r` | 1024 | 13 → 4045 | 9.9 → 83 | 9.6 → 247 | 346 → 2807 | 343 → 14404 |
| | 65536 | 967 → 259951 | 944 → 5082 | 943 → 16500 | 2489 → 147255 | 1363 → 878691 |

- data が短い時は数 ns (Python は 15〜180 ns)。長い時は byte ごとの費用で、長さに比例する。
- 最も悪いのは印の最初の byte が続く data で、C は 1 byte に 4 ns、TypeScript は 13 ns。最初の byte を探す関数を、見つかる
  たびに呼び直すため。それでも長さに比例し、2 乗にはならない。
- TypeScript の 65536 byte は、検査の有無に関わらず、時々全体が約 15000 ns 遅くなる。表は速い方。

## これは X を意味しない

- 長さが後で決まる配列の全部を見る、という意味ではない。終わりが次の文字列で決まる配列だけ。
- EncodedSize (nast2go、nast2ts) が失敗する、という意味ではない。数えるだけで byte を作らないので、1 は見ない。
- escape する、という意味ではない。encode は値を変えない。

## 代替案

- **印を escape して書く**: escape の規則は format ごとに違い、.bgn に書いていない事を足す事になる。
- **decode の側で気付く**: 短く読んだ結果も正しい packet なので、分からない。

## 確かめ方

`test/encode_without_checks/run.py` の `mark_*` と `magic*` (全言語)、`--checks-off` で option を付けた時。nast は
`src/core/nast/test/mark_in_data_test.py`。警告の一覧は `test/terminator_warning/run.py`。
