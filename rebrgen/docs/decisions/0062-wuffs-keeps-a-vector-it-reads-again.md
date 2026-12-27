# ebm2wuffs は、後で読む vector を、上限のある固定長の配列に保存する

## 状態

決定 (2026-12-27、user が案のとおりに了解)。実装は ebm2wuffs で 1 段ずつ進める。

## 日付

2026-12-27

## 判断

ebm2wuffs は、decode の中で後から読まれる vector field (要素が整数か enum の物) を、struct が持つ `array[N] base.uK` と長さに保存する。

- N は program 全体で 1 つの config の値で、既定は 4096 とする。field ごとの指定は、要る形式が出てから足す。
- N を超える入力は、decode の失敗 (`"#<field> is longer than the N elements kept"`) にする。
- 後で読まれない vector は今のまま保存せず、token だけを出す。
- token の流れ (ADR 0032) は、保存する vector でも今のまま出す。
- 添字が長さより小さいことの証明は、別の ADR (0063) で扱う。

## 動機

- **enough to represent formats**。
  - ebm2wuffs の失敗 233 件 (wl23 の default) のうち 124 件は、保存されない vector が直接の原因である。
  - 123 件は、vector field が struct に無いので `wuffs gen` の check で落ちる。
  - 1 件 (tcp_end_of_options_nonzero_padding) は、variant の vector を空の配列として検査して、いつも通ってしまう。
- **write once generate any language code**。
  - 他の言語では、`isZero(padding)` や `isUTF8(data)` は読んだ byte に対して働く。
  - Wuffs だけが黙って空の配列に対して働く今の形は、同じ .bgn から違う意味のコードを作っている。
- 保存できない時、上限を超えた時は、必ず見える失敗にする。黙って空にしない。

## 失う物

- 要素が N (既定 4096) を超える vector を持つ入力は、他の言語が読めても、ebm2wuffs では decode の失敗になる。言語の間で、受け入れる入力の集合が N で割れる。
- 保存する vector 1 つにつき、struct が N × 要素の大きさ + 8 byte 大きくなる (下の表)。

## 数 (example/ と test/inputs.json の形式)

save/gD (442 個の .bgn。ebm2wuffs が通る 372 個) の生成物を調べた。encode 以外の関数で、struct に無い field を読んでいる所を拾い、.bgn の宣言で vector の物だけを残した。

- 保存の対象 (後で読まれる vector、要素が整数か enum): 54 個。.bgn にして 18 個。
- 後で読まれるが、要素が format で保存できない物: 53 個 (tls_record、tpm2、webauthn、zstd_frame など)。生成時の error のまま残る。
- sizeof の増え方 (N = 4096、struct ごと、大きい順に 10 個):

| 増える byte | struct | .bgn |
|---|---|---|
| 16408 | ArrayElement | src/test/array_element_argument.bgn |
| 8208 | BytesVecPair | src/test/bytes_compare.bgn |
| 8208 | Session | example/webauthn.bgn |
| 8208 | OIDFilter | example/tls_record.bgn |
| 8208 | HKDFLabelDetail | example/tls_record.bgn |
| 8200 | TrailingWords | src/test/trailing_repeat.bgn |
| 8200 | TrailingLittleWords | src/test/trailing_repeat.bgn |
| 4104 | UnsignedLengthCompare | src/test/unsigned_length_compare.bgn |
| 4104 | U64LessThanLength | src/test/unsigned_length_compare.bgn |
| 4104 | S64LessThanLength | src/test/unsigned_length_compare.bgn |

- 今の struct は、同じ package の struct を field に持たない (ADR 0032) ので、入れ子で掛け算にはならない。
- 実際の入力で 4096 を超える物: 0 件。保存の対象を持つ形式の入力 127 件は、どれも file 全体で 4096 byte 以下である。

## 候補の比較

| | (a) 呼ぶ側の work buffer | (b) 上限のある固定長の配列 | (c) 読みながら検査 | (d) 今のまま |
|---|---|---|---|---|
| 形 | `decode?(dst, src, workbuf: slice base.u8)` と `workbuf_len()`。byte は workbuf に写し、field は位置と長さを持つ | struct に `X_buf : array[N] base.uK` と `X_len : base.u64` | 保存せず、読んだ byte を 1 つずつ検査する loop に直す | 保存しない |
| 動く見込み (`wuffs gen` まで) | (b) と同じ | 20 件 (下の表)。index の証明を直せば最大で約 110 件 | 1 件 (tcp の isZero) と、trailing の一部 | 0 件 |
| suspend をまたいだ時 | 正しい。ただし呼ぶ側が、再開のたびに同じ workbuf を渡す約束が要る (Wuffs の慣習と同じ。破られても検出できない) | 正しい。約束は要らない | 正しい | — |
| 呼ぶ側の API | 変わる。保存する format の decode に引数が 1 つ増え、入れ子の decode にも渡していく (slice は struct の field にできないので、引数で渡すしかない) | 変わらない。sizeof が増える | 変わらない | — |
| memory の上限 | 呼ぶ側が決める。`[..]u8` は長さが前もって分からないので、`workbuf_len()` の max は「無限」になる (std の慣習では、header から決まった値を返す) | 生成時に決まる。N × 保存する vector の数が、struct の大きさに乗る | 要らない | — |
| `[]format` のような byte でない要素 | 扱えない (workbuf は byte。要素の struct を置けない) | 扱えない (Wuffs は同じ package の struct を struct の field に埋め込むと C が compile できない。ADR 0032) | 物による | — |

- (a) と (b) は、上限を超えた時の扱い (見える失敗) も、token の流れも同じにできる。違いは「memory を誰が持つか」と「API が変わるか」である。
- (c) は一般の関数 (`isUTF8(data)` のように slice を受ける fn) には使えない。fn の本体を、読みながらの状態機械に作り直すことになる。

## 試作 (utf8_test、手で書いた Wuffs)

場所は save/proto0062/ (commit しない)。

- utf8_a2.wuffs (a): decode に `workbuf` を足し、`ebm2wuffs_wb_used`、`data_off`、`data_len` を struct に持つ。
- utf8_b2.wuffs (b): `data_buf : array[4096] base.u8` と `data_len` を持つ。
- どちらも、copy は `limited_copy_u32_to_slice!` で token と同じ量を写し、token は 1 回の loop (今の固定長 byte 配列と同じ形) で出す。

結果:
- 生成された `isUTF8` のままでは、どちらも decode の部分は check を通り、`isUTF8` の中で止まった。prover が `(i ~mod+ 2) < len` から `(i ~mod+ 1) < len` を出せない。これは保存とは別の原因である。
- `isUTF8` を手で「縮めていく slice」の形に書き直すと、どちらも `wuffs gen` を通った。
- utf8 の 19 入力 × default / chunked = 38 回: (a) も (b) も 38 PASS / 0 FAIL。failure_case 9 件 × 2 は `validation failed` で失敗する。
- 上限: 5000 byte の入力は、(a) が `data is longer than the work buffer`、(b) が `data is longer than the 4096 bytes kept` で失敗した (default / chunked とも)。ちょうど 4096 byte は通った。

### 保存した後で、何で止まるか

試し方: 足りない field の所に、仮の `X_stub : array[4096] base.u8` を置いて `wuffs gen` だけを走らせた。中身は読み込みで埋めていないので、実行は試していない。

| format | 件数 | 保存した後の最初の止まり方 |
|---|---|---|
| trailing_repeat | 29 | prover: `((a ~mod- b) ~mod- 1) < v.length()` (末尾の run を後ろから見る添字、ADR 0055) |
| utf8_test | 19 | prover: `(i ~mod+ 1) < data.length()` (上の試作) |
| tls_record | 18 | prover: trailing_repeat と同じ形 (zeros :[..]u8(0)) |
| array_element_argument | 16 | `wuffs gen` 通る |
| bytes_compare | 16 | prover: `0 < data.length()` |
| asn1 | 11 | byte でない要素 ([]LongFormTagByte)。仮の u8 では先へ進めない (`base.u8.partial`) |
| unsigned_length_compare | 7 | prover: `this.i < data.length()` |
| union_field_length | 4 | `wuffs gen` 通る |
| state_argument | 2 | byte でない要素 (`base.u8.data`) |
| softether | 1 | prover: `0 < data.length()` |

- 保存だけで `wuffs gen` まで進む見込みは 20 件である。
- 約 90 件は、次に「添字が長さより小さい」ことの証明で止まる。これは保存とは別の仕事 (生成する添字の式と、証明の書き方) である。

## これは X を意味しない

- 全部の vector を保存する、ではない。後で読まれない vector (token を出すだけで足りる物) は今のまま保存しない。memory は、後で読む vector の分だけ増える。
- token の流れをやめる、ではない (下記)。
- `[]format` (要素が struct の vector) を扱う、ではない。生成時の error のまま残す。
- N を超える入力を受け入れる、ではない。超えたら decode の失敗であり、上限は config で変える。

## token の流れ (FIELD_STORE) を残すか

- 残すことを勧める。
- 保存する vector でも、token は今と同じ順に、同じ長さで出す。harness の round-trip と chunked の比較は、そのまま使える。
- 呼ぶ側には「値は token の範囲を見る」という同じ読み方が残る。保存は decode の中の検査のためだけにある。

## 勧め

(b) を勧める (親の agent も同じ)。

- 呼ぶ側の API が変わらない。入れ子の decode に何も渡さずに済み、ADR 0059 の window と同じく、struct の field で閉じる。
- suspend をまたいでも、呼ぶ側との約束が要らない。
- `[..]u8` は長さが前もって分からない。(a) にしても、`workbuf_len()` で上限を言えない。上限を決める点では (a) も (b) も変わらない。
- (b) を後で (a) に替えることはできる。保存する所を「配列の slice」から「workbuf の slice」に替えるだけで、token の流れと上限の失敗は同じだからである。

案として決めた点 (2026-12-27 に user が了解):
1. N は program で 1 つの config の値 (既定 4096)。field ごとの指定は、要る形式が出てから。
2. 保存するのは、後で読まれる vector だけ。
3. 添字の証明 (約 90 件) は、別の ADR (0063) に分ける。

## 代替案

上の表の (a)、(c)、(d)。
