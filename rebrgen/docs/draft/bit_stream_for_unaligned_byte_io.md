# byte に揃わない format の byte 版を bit stream 版で実装する (提案)

状態: **提案** (2026-12-24)。決定ではなく、実装もしていない。関連: `docs/decisions/0046-very-slow-bit-ops-reference-semantics.md`。

## 背景

bit field は、byte に揃うまでを 1 つの group にまとめて読み書きする (`transform/bit_fields.cpp`)。まとめられない bit field (`[n]u1`、一部の経路だけが揃う分岐など) には byte 版の code が無く、生成時に error になる。Go で生成できない format は 12 ある。

## 判断 (案)

byte に揃う group を作れない関数は、byte 版の本体を「状態 0 で bit stream 版を呼び、端数の bit が残れば error」にする。byte に揃うかどうかは実行時に決める。揃う関数は今のまま。

## 論点と推奨

### 1. bit stream 版を作る範囲

揃わない関数を U とする。U が呼ぶ先だけでは足りない。`[n]S4` (S4 は 4 bit) では S4 が U で、その byte 版は必ず端数の error になる。T 全体は揃うのに失敗するので、U を呼ぶ側も bit stream 版で動かす必要がある。

Go の行数 (U の数 / 呼び出し先まで / 呼び出し元も含む / 全関数 = 今の flag):

```text
swf_rect 1 / 275 / 275 / 275、bit_int 1 / 108 / 108 / 108、sid 1 / 200 / 200 / 200
deflate_block 2 / 184 / 184 / 347、dq4 1 / 210 / 655 / 3073、ripple 1 / 178 / 518 / 1283
can 2 / 606 / 606 / 606、ac3 2 / 1503 / 1708 / 1708、quic_packet 3 / 2109 / 2131 / 2145
analyze_block_trait 1 / 242 / 242 / 248、3gpp_mib 2 / 230 / 230 / 374、partial_bit_union 1 / 95 / 95 / 362
```

(3gpp_mib, ac3, partial_bit_union は、小さな struct を整数として読むため呼び出しが見えず、少なめに出ている)

- **a.** 呼び出し先だけ: 最小。失うもの: `[n]S4` のような形が実行時 error になる。
- **b.** 呼び出し元も含む (推奨): 正しい。失うもの: 揃っている親の関数も遅くなる。byte に揃って終わると静的に分かる U で遡りを止めれば減らせる。
- **c.** 全関数: 範囲の計算が要らない。失うもの: dq4 で 655 行が 3073 行になる。

### 2. 端数の bit が残ったとき

- **a.** decode / encode とも error (推奨): format に padding が書かれていないと分かる。失うもの: deflate の末尾のように「残りは捨てる」形式は、padding を書くか bit stream 版を直接使う必要がある。
- **b.** encode は 0 で埋め、decode は捨てる: すぐ使える。失うもの: 書き漏らした padding に気づけず、黙って通る。

### 3. flag なしで作るか

- **a.** 常に作る (推奨。影響する関数だけ): 普通の生成で正しく動く。`--very-slow-bit-ops` は今の意味 (全関数の bit stream 版) で残す。失うもの: RuntimeState と *BitStream が、頼んでいない利用者の公開 API に増える。遅い code が出たことに気づきにくいので、生成時に関数名を警告する。
- **b.** flag を付けたときだけ: API と速さが予想どおり。失うもの: 既定では今と同じ生成 error。

### 4. compile できない 7 format

12 のうち 7 つは、この案とは別の原因で、生成 error になる前から Go で compile できなかった。この案の対象には入れず、個別に直す。

- can: group の先頭を通らない経路の修正 (`3e61497d`) で、Go の compile error は 0 件になった。
- ac3: 同じ修正のあと 6 件残る。
- 3gpp_mib, partial_bit_union: 小さな struct を整数に変換する code が誤り。
- analyze_block_trait: encode の中の input.get。
- quic_packet: config の URL がそのまま package 名になる。
- ripple: u8 を u32 に代入。

最初の対象は deflate_block, dq4, sid, swf_rect, bit_int の 5 つ。
失うもの: 7 つは当面 error のまま。

### 5. 速さ (Go、1 回の処理。header は 20 byte に u4×2 と u3+u13 を含み、長さの u16 が続く)

```text
                       byte 版      bit stream 版
header decode          13 ns        437 ns (約 33 倍)
header encode          13 ns        436 ns (約 33 倍)
+ [1024]u8 decode      12 ns        約 20 µs (byte 版は copy しないので、倍率は意味が薄い)
+ [1024]u8 encode      23 ns        約 14 µs (約 600 倍)
```

bit stream 版は約 50〜74 MB/s。小さな header なら許せるが、大きな payload を持つ format では重い。

- **a.** そのまま (推奨。まず正しさ)。
- **b.** 現在の位置が byte 境界なら byte 列をまとめて読む: payload の遅さはほぼ消える見込み (未計測)。失うもの: 参照意味論 (ADR 0046) の実装に最適化が混ざる。入れるなら byte 版から呼ぶ側だけにする。

## 実装で見込む作業

- ebmgen: U と範囲の計算、本体の差し替え (unsupported_byte_io.cpp の ERROR_REPORT の置き換え)。EBM の構造の変更は要らない見込み。
- ebm2go: bit stream 版は slice 用だけ。io.Reader / io.Writer、Append、EncodedSize から呼ぶ方法が要る。ここが一番の未解決点。間に buffer を挟むと、Read は必要な長さが分からない。各 IO 用の bit stream 版を作ると code が最大 4 倍になる。
- 他の言語: bit stream 版を実行して確かめたのは Go だけ。言語ごとに確認が要る。

## 残る制限

is_peek、offset 付きの read、SCAN_UNTIL は bit stream 版でも byte 単位のまま (ADR 0046)。これらを含む U は error のままにする。

## 代替案

- 固定長の配列だけを要素ごとに展開する: 速い。可変長に効かず、変換できる format に該当が無い。
- 何もしない (生成 error のまま): 安全。上の 5 format が使えない。

## 進め方

swf_rect, bit_int, sid を対象に、Go の slice 用だけで試作し、IO ごとの方法を決めてから他の言語へ広げる。
