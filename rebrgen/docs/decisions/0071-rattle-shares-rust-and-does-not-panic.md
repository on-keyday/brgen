# ebm2rattle は ebm2rust の hook を使い、memory の byte を読み、panic しない

## 日付

2026-12-29

## 判断

ebm2rattle は Rust として書ける範囲の Rattle (Rust dialect、`.rs`) を出す。hook は ebm2rust の物を include
して使い、違う所 (入出力、error、panic しない計算) だけを自分で持つ。

- **共有**: `src/ebmcg/ebm2rattle/visitor/` の多くは ebm2rust の hook を include する 1 行の file。違いは
  ebm2rust の `config.byte_slice_io` (ebm2rattle だけが true にする) と、
  `Statement_PROGRAM_DECL_before_class.hpp` で入れ替える config に集める。ebm2rust の出力は変えない。
- **入出力**: `decode(&mut self, input: &[u8], offset: &mut usize)` と `encode(&self, output: &mut Vec<u8>)`。
  stream (`std::io::Read` / `Write`) からは読み書きしない。読むのは全部 `brgen_take`、
  field を切り出して書くのは `brgen_part` を通る。
- **panic しない**: Rattle では panic は unwind せず abort する。値は入力から来るので、decode、encode、getter、
  setter の中の演算は panic しない形にする。
  - `+` `-` `*` は型の幅で折り返す (`wrapping_*`)。`<<` `>>` は幅以上なら 0 (`unbounded_*`)。
    他の言語 (Go など) と同じ値にするため。
  - `/` `%` の 0 割りは `Err(Error::DivisionByZero)`、無い要素は `Err(Error::IndexOutOfRange)`、
    無い field は `Err(Error::AssertError(..))`。Option を返す getter の中では None。
- **.bgn の fn**: 無い field、無い要素、0 割りになりうる fn は、ebmgen が失敗しうる fn にして `Result` を返させる
  (ADR 0057、2027-01-02)。印の無い fn は、起きないと示せた物だけなので、検査を出さない。前は値だけを返す fn に panic が残り、
  場所付きの warning を出していた。`ebmgen --no-function-check` で切った時は残り、warning は ebmgen が出す。

## 動機

- write once generate any language code: Rust に似た言語なので、Rust の hook をもう 1 組書いて別々に直す事を避けた。
- 証明を付ける次の段で、契約を書く場所を少なくする。list を読む関数は契約が書けるが、`Read` を実装した
  任意の型と `io::Error` が相手だと「何 byte 読んだか」を書けない。検査が Err を返す形なら、
  panic しない事の証明に、入力についての前提が要らない。

### stream から読まない事で失う物

- 入力の全部を、decode の前に memory に置く必要がある。大きい file や、終わりの分からない接続は、
  使う側が区切りを見つけて切り出す。
- 途中まで届いた入力から続きを読む事はできない。`Error::EndOfInput` の後は、増えた入力で初めから読み直す。
- 1 つの接続から続けて読む時は、`decode_slice` が返す残りか、`offset` を使う。

## 具体例

`data :[n - 1]u8` の長さは `u8::wrapping_sub(self.n, 1)` になる。n が 0 なら 255 byte を読もうとし、
入力が足りなければ `Error::EndOfInput` で終わる。

    self.items.get_mut(self.k as usize).ok_or(Error::IndexOutOfRange)?      // 書き込む場所
    self.items[brgen_index(self.k as usize, self.items.len())?]             // 読む場所

## これは X を意味しない

- **Rattle で compile できた、という意味ではない。** Rattle の compiler は配布された binary が無く、作るには
  32 GiB の memory と数時間が要る。今の確認は全部 rustc (`-C panic=abort -C overflow-checks=on`) による。
  そのため runner は CI の一覧 (`test/unictest.json`) に入れない。Rattle のある機械では
  `src/ebmcg/ebm2rattle/check_with_rattle.py` が同じ試験を `rattle build --unproved` で流す。
- 証明された code を出す、という意味ではない。`--unproved` で通る事が先で、契約はその次。
- どの入力でも abort しない、という意味ではない。自分を含む形式 (木など) を深く入れ子にした入力は
  stack を使い切る事があり、これは他の言語と同じ。memory が足りない時も同じ。
- 折り返した値が正しい、という意味ではない。広い型で計算する事は ebmgen の仕事で、ebm2rattle は独自に広げない。

## 代替案

- **桁あふれを検査して Err にする**: おかしな入力を早く断れるが、他の言語が受ける入力を断る事があり、
  値だけを返す関数の戻り値の型まで変わる。
- **ebm2rust に option を足すだけにする**: 出力の言語としての名前、error の型、試験の compiler が違うので分けた。
