# 失敗しうる fn の失敗は、呼び出し側へ伝わる

## 日付

2026-12-27

## 判断

`error(...)` や assert を持つ fn を「失敗しうる fn」とし、失敗したら、呼び出した format の decode / encode も
その場で失敗する。

1. 失敗しうる fn は ebmgen が推論して印を付ける。.bgn には何も書かない。
2. `bool` を返す fn の assert は、これまでどおり `false` を返す (ADR 0033)。印は付かない。
3. 失敗は必ず伝わる。format の中で受けて続ける書き方は無い。

## 動機

- **enough to represent formats**。fn の中で見つけた誤りを decode の失敗にする道が無く、`bool` 以外を返す fn の
  assert と、fn の `error(...)` は生成時の error にしていた。検査を fn に分けて書けなかった。
- **write once generate any language code**。値を返さない fn の `error(...)` は断られずに生成され、言語で結果が分かれていた
  (2026-12-27 の測定)。

| 値を返さない fn の `error(...)` | 言語 |
| --- | --- |
| 例外が decode の失敗になる | python、ruby、php、lua、ts、scala、rmw |
| 宣言だけで compile できない | c、cpp、go、rust、llvm、hike |
| fn は通るが、文として書いた呼び出しが compile できない (`;` が無い。別の原因) | java、csharp、zig |

失う物:

- 本体に assert を足すと、生成した fn の宣言が、.bgn の宣言を見ても分からない形で変わる (go、rust、c)。
  気付けるように、印の付いた fn の名前と理由を生成時に stderr へ出し、生成した fn の上の comment にも理由を 1 行書く。
- 呼び出しを式から文へ引き出すので、一時変数が増える。
- 失敗から回復する format は書けない。

## 具体例

```
fn half(n :u8) -> u8:
    n % 2 == 0
    return n / 2

format A:
    a :u8
    b :u8
    b == half(a)
```

| 入力 | 結果 |
| --- | --- |
| `04 02` | 成功 |
| `03 01` | 失敗 (half の assert) |

| 言語 | 宣言 | 呼び出し |
| --- | --- | --- |
| go | `func Half(N uint8) (uint8, error)` | `if result, err := Half(a.A); err != nil { return err } else { tmp = result }` |
| rust | `-> Result<u8, Error>` | `tmp = half(self.a)?;` |
| c | `int half(uint8_t n, uint8_t* ebm_result)` | `if (half(self->a, &tmp) != 0) { return -1; }` |
| python、rmw | 変わらない | 変わらない (例外、ERROR 命令が伝わる) |
| lua、ruby、php、ts、dart、java、csharp、kotlin、scala、swift | 変わらない (swift の fn は元から `throws`) | `tmp = half(a)` (例外が伝わる) |
| cpp | `Error<> half(uint8_t n, uint8_t& bgn_result)` | `if (auto bgn_err = half(a, tmp)) { return bgn_err; }` |
| hike | `func half(n uint8) (uint8, int)` | `tmp, st = half(a)`、`if st != 0 { return st }` |
| llvm | `define i32 @half(i8 %n, ptr %bgn_result)` | `br` で分け、失敗なら `ret i32 %st` |
| wuffs | `pri func A.half!(n: base.u8) base.status` (結果は struct の field `ebm2wuffs_result_half`。C から呼べる method には、読むための `ebm2wuffs_get_<fn>()` も書く) | `st = this.half!(n: this.a)`、`if not st.is_ok() { return st }`、`tmp = this.ebm2wuffs_result_half` |

他の言語は、この形を持つまで、印の付いた fn のある .bgn を生成時の error にする。

EBM では次の 2 つを足す。

- `FunctionAttribute.can_fail` と、最初に見つけた理由 `FunctionDecl.fail_reason`。
- 文 `FALLIBLE_CALL` (結果を入れる変数、CALL の式)。「呼んで、失敗したら、この関数も同じ失敗で抜ける」。

### 印が付く条件

- 本体に `error(...)` がある (`bool` を返す fn も)。
- `bool` 以外を返す fn の本体に assert がある。
- 印の付いた fn を呼ぶ。`bool` を返す fn も含む。`false` に変えると、`!check(x)` で失敗が合格に化けるため。

再帰と相互再帰があるので、印が増えなくなるまで繰り返す。

### 呼び出しの引き出し

`x = g(a) + f(b)` の f に印があれば、`t1 = g(a)`、`t2 = f(b) (失敗したら抜ける)`、`x = t1 + t2` にする。

- 評価の順は左から右のまま。f より左の呼び出しと input の読みも、一緒に引き出す。
- `&&`、`||`、`? :` の、評価されない側の呼び出しは実行しない。条件を変数に取り、`if` の中で呼ぶ。
- `elif` と match の条件、loop の条件と増分も、元の式が評価される時にだけ呼ぶ。
- 配列の長さに使うと、型が持つ長さの式は空になる。decode は、引き出した結果の変数で長さを決める。

失敗しない fn でも、field か状態変数を変える fn の呼び出しは同じ形で引き出す (2027-01-02 に追加)。C、C++、Go、Nim、
OCaml、Ada は operand の評価の順を決めておらず、Rust は読みと変更が同じ式にある code を断るため。

- 引き出すのは、同じ式の中に、その呼び出しで変わりうる別の部分がある時だけ。呼び出しより左の、変わりうる値も先に変数へ取る。
- 代入は、対象の添字、値の順。`a[f()] += g()` の `f()` は 1 回だけ呼ぶ。
- 確かめる試験は `test/eval_order`。

次の所には文を置く場所が無いので、印の付いた fn を呼ぶと、理由と場所を書いて生成時の error にする。

- 定数、enum の値、cast の fn
- field のある `if` / `match` の条件 (field を持つ場所を選ぶのにも、同じ条件を使うため)。field の無い分岐では使える
- union の getter / setter のように、ebmgen が作る関数の中

### この仕組みを使う予定の物

ADR 0056 の 0 での除算、rust の、bit field への代入の失敗 (`a01b18690`) も、同じ印で伝える。

## 代替案

- **宣言に書かせる** (`fn f() -> u64 or error`): 失敗しうることが宣言で分かる。文法が増え、今ある .bgn を書き換えることになるので退けた。
- **`bool` の fn の assert も失敗に揃える**: 規則は 1 つになる。`isUTF8(data) == true` のような検証の fn の意味が変わるので退けた。
- **`is_error(f(x))` で受けられるようにする**: 回復が書ける。「T、または失敗」の型が全 backend に要るので退けた。
- **例外の言語では引き出さない**: 一時変数が減る。EBM の形が言語で変わるので退けた。

## 関連

- `0033-assert-context-dependent-lowering.md` (追記の「`bool` 以外は生成時の error」を、この ADR が置き換える)
- `docs/draft/failing_functions.md` (案の時の比較と測定)
