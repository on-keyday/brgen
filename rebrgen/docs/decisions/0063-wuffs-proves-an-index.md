# ebm2wuffs は、Wuffs の prover が証明できない添字を、検査を足して書く

## 状態

決定 (2026-12-27)。3 は getter を (d)、`fn` を当面 (c)、先で (b) とする。(a) は採らない。

## 日付

2026-12-27

## 判断

Wuffs は、配列と slice の添字が長さより小さいことを、生成時に証明できないと `wuffs gen` で止める。
ebm2wuffs は、証明できない添字の前に、添字を長さと比べる検査を書く。

1. coroutine (decode) の中では、範囲の外なら `return "#error"` にする。固定長の配列 (前から)、保存した vector (ADR 0062、N と比べる)、slice (長さと比べる) のどれも同じ形。
2. 要素への代入 (`bytes[i] = input.get()`) では、値を読んでから添字を検査する。読むのは `?` の呼び出しで、prover はそこで添字について知っていたこと (loop の `i < 2`) を捨てるため。
3. pure な関数 (`fn` と property の getter) の中では、status を返せない。
   - getter は (d): decode が union のどの member を取ったかを `case_of_<union の field> : base.u8` (0 は何も無い、k は k 番目) に覚え、getter は条件を計算し直さず、それを見る。名前と値は ebm2c の案に揃える。条件を計算し直すと、decode の時と食い違い得る。
   - `fn` は当面 (c): 計算した添字 (`data[i + 1]`) を、場所と理由を付けて生成時の error にする。名前と literal の添字は source の検査に任せる。
   - ADR 0057 (fn の失敗を呼び出し側へ伝える) が統合に入り、ebmgen が「失敗し得る fn の呼び出し」を扱う形になったら、(b) を見直す。
   - 追記 (2027-01-02): ebm2wuffs も失敗しうる `fn` を書くようになった (`!` の関数が base.status を返す)。その中なら (b) のように失敗させられるが、証明できない添字は今も (c) のまま断る。

## 動機

- **write once generate any language code**。範囲の外の添字は、多くの言語では実行時の失敗になる (各 generator の出力では確かめていない)。Wuffs だけ生成できないか、黙って違う値を返すのは避ける。
- 検査は、source の検査 (`i < data.length`) が成り立つ所では通らない。足す検査は、prover に事実を渡すためにある。

## 数 (save/gR の 268 EBM、ADR 0062 の後)

- `wuffs gen` を通る物: 222 個。prover の失敗: 9 個。
- 1、2 で通った物 (517e6f37d、9e37e0e9d): read_into_element 6/0、compound_assign 6/0、tls_record 30/6、trailing_repeat 16/42。
  - tls_record と trailing_repeat の失敗は、末尾の run (`[..]u8(0)`) を後ろから見る local の slice が埋まっていないため (ADR 0032 の TODO: 残り全部の peek は token だけ出す)。検査が、空の slice を範囲の外として見える失敗にした。保存は別の仕事。
- 残る 5 個は、どれも pure な関数の中:

| .bgn | 関数 | 証明できない式 | 前にある検査 |
|---|---|---|---|
| example/feature_test/utf8_test.bgn、safetensor.bgn、softether.bgn | isUTF8 (example/utf8.bgn) | `data[i + 1]` | `i + 2 < data.length` |
| src/test/narrow_index.bgn | getter `a()` | `fixed[n]` (n は u8、fixed は [4]u8) | 無い (decode の中の同じ条件には 1 の検査がある) |
| src/test/unsigned_length_compare.bgn | getter `y()` | `data[i]` | `i >= data.length \|\| ...` の左 (Wuffs は `or` の左から事実を取らない) |

- isUTF8 の `i + 2 < len` から `i + 1 < len` は、`~mod+` (2^64 で回る) では成り立たない。prover の言うことは正しい。

## 3 の案 (pure な関数の中)

| | 形 | 範囲の外の時 | 大きさ |
|---|---|---|---|
| (a) 0 を返す | `if not (i < len) { return 0 }` (bool は false) | 黙って 0 / false | 小 |
| (b) 失敗の印 | 関数を impure (`!`) にし、範囲の外で `this.ebm2wuffs_index_fault = true` にして 0 を返す。decode は呼んだ後に印を見て `"#error"`。式の中の呼び出しは、前の文の変数に移す | decode の失敗 (見える) | 大 (呼び出しを文に移す仕組み) |
| (c) 生成時の error | 証明できない添字を持つ pure な関数を、理由を付けて生成時の error にする | 生成しない (見える) | 小 |
| (d) getter は decode の結果を使う | getter は条件を計算し直さず、decode が選んだ枝 (variant の選択肢) を struct に持って、それを見る | 添字が無くなる | 中。getter だけ |

勧めは getter が (d)、`fn` が (b) で、上のとおり決まった。
- getter の条件は decode で 1 度検査してある (1)。計算し直さなければ、添字も `or` の左の問題も消える。
- `fn` (isUTF8) は、他の言語と同じく範囲の外で失敗させるには (b) しかない。(a) は黙った違いになる。
- (b) が大きすぎるなら、それまでは (c) にして、見える失敗のままにする。

isUTF8 を `~mod+` でない足し算で書けば (c) を待たずに通るか、手で試した (save/p63/t1.wuffs)。通らなかった:
- `i + 1` は、`i < len` だけでは u64 に収まると言えない (`(i + 1)` の範囲が 2^64 まで)。i を `base.u64[..= 0xFFFF_FFFF]` にし、長さを先に比べても、
- `(i + 2) < len` から `(i + 1) < len` を prover は出さない。`assert ... via "a < b: a < c; c <= b"(c: i + 2)` も、`(i + 1) < (i + 2)` を証明できずに止まる。`((i + 2) - 1)` と書いても同じ。
- 通すには、添字ごとに source の検査を指す assert が要る。どの検査が効くかは generator に分からない。

## 実装した後に残る物 (2026-12-28)

- 1 の検査は、式の前の文として書く。`i >= data.length || data[i] == 2` の右の `data[i]` の検査も式の前に来るので、左が真で右を見ない時にも働く。unsigned_length_compare の i = 2^31、2^32 の 4 入力が、他の言語では通るのに `#error` で失敗する (前は wuffs gen で落ちていた)。`and` / `or` の右の検査を、左の結果の下に置く形が要る。
- 268 EBM で: 5dfa1b4b3 で 5 file が生成時の error (どれも前から wuffs gen で落ちていた)。1cc656e40 で 153 file が変わり、129 file が wuffs gen と入力を通る (2048 PASS / 10 FAIL。FAIL は tls_record 6、unsigned_length_compare 4)。

## これは X を意味しない

- source の検査を消す、ではない。`i + 1 < data.length` のような検査は今のまま書く。足す検査は、その後ろで prover に事実を渡す。
- `~mod+` をやめる、ではない。整数の幅 (f21b6acb の後) は別に扱う。
- 末尾の run の保存 (trailing_repeat、tls_record の失敗) を扱う、ではない。
