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

- 本体に、あるとは示せない要素か field の読み、0 でないと示せない除数、収まると示せない商か float から整数への
  変換がある (`bool` を返す fn も。2027-01-02 に追加、下の「fn の中の検査」)。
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

cast の fn と、field のある分岐の条件では、先に長さや `available(x)` を調べる形に書けば印が付かない。

### fn の中の検査 (2027-01-02 に追加)

fn の中で、無い要素、無い field を読むか、0 で割れば、その fn は失敗する。それまでは言語で分かれていた
(C、C++、LLVM は範囲の外を読み、Rattle は abort し、Python と TypeScript は違う値で続く事があった)。

起きない事を ebmgen が示せる所には、検査も印も付けない。見分けられない所は、必ず検査を付ける側に倒す。
fn の本体だけを、評価される順に見る。見分ける形は次の物。

| 形 | 例 |
| --- | --- |
| 長さで終わる loop | `for i := u64(0); i < xs.length; i += 1:`、`for i in xs.length:` |
| 先に比べた長さ。`if` / `elif` / `else`、`match`、`? :`、`&&`、`\|\|`、assert、途中の return と break | `if xs.length == 0:` `return 0` の後の `xs[0]` |
| 1 つ前と 1 つ後 | `i > 0 && xs[i - 1] > xs[i]`、`if i + 1 < xs.length:` の中の `xs[i + 1]` |
| 固定長の配列と、余りか下の bit | `[4]u8` の `xs[i % 4]` |
| field と同じ条件、全ての値を覆う match、`available(x)` | `if has_mask == 1:` の field を、同じ条件の中で読む |
| 除数が 0 でない事 | `b != 0 && a / b == 2` |

途中で配列、添字、条件の field に代入すれば、知っていた事は忘れる。fn を呼んだ時も、その fn が変えうる物は忘れる。

**利用者から見て変わる事。** 印の付いた fn は宣言が変わる。次の fn は、`xs` に 3 つ目の要素があると示せない。

```
fn third(xs :[]u8) -> u8:
    return xs[2]
```

| 言語 | 今までの宣言 | 印の付いた後 | 自分の code で呼んでいる時に直す事 |
| --- | --- | --- | --- |
| c | `uint8_t third(VECTOR_OF(uint8_t) xs)` | `int third(VECTOR_OF(uint8_t) xs, uint8_t* ebm_result)` | 結果を受ける変数を渡し、戻り値が 0 かを見る |
| cpp | `std::uint8_t third(const std::vector<std::uint8_t>& xs)` | `Error<> third(const std::vector<std::uint8_t>& xs, std::uint8_t& bgn_result)` | 結果を受ける変数を渡し、戻り値の error を見る |
| go | `func Third(Xs []uint8) uint8` | `func Third(Xs []uint8) (uint8, error)` | `err` を受ける |
| hike | `func Third(xs []uint8) uint8` | `func Third(xs []uint8) (uint8, int)` | 2 つ目の値が 0 かを見る |
| rust、rattle | `pub fn third(xs: &[u8]) -> u8` | `pub fn third(xs: &[u8]) -> Result<u8, Error>` | `?` か `match` |
| zig | `pub fn third(...) u8` | `pub fn third(...) anyerror!u8` | `try` か `catch` |
| ada | `function Third (Xs : ...) return Bgn.U8` | `procedure Third (Xs : ...; Result : out Bgn.U8; St : out Bgn.Status)` | 式から文にし、`St` を見る |
| llvm | `define i8 @third(ptr %xs)` | `define i32 @third(ptr %xs, ptr %bgn_result)` | 結果を受ける場所を渡し、戻り値が 0 かを見る |
| python、ruby、php、lua、ts、dart、java、csharp、kotlin、scala、elixir、julia、nim、d、ocaml | - | 同じ | 無し。言語の例外 (`IndexError` など) か違う値の代わりに、生成した error (`BgnError` など) が出る |
| swift、odin | `throws`、`(bgn_value, bgn_err)` | 同じ | 無し |
| wuffs | - | 添字が示せない source は、前から生成時の error ([[0063-wuffs-proves-an-index]]) | .bgn で先に長さを調べる |

どの fn に付いたかは、生成時に stderr へ出る (`t.bgn:1: note: fn third can fail (index out of range at t.bgn:2)`)。
宣言を変えたくなければ、先に長さを調べる形に .bgn を書く。

example/ と src/test の今ある .bgn では、印の付く fn は 0 個。そのために 4 つの fn を書き直した。読めるデータは変わらない。

| fn | 書き直した形 | 前後で違う所 (乱数の入力で比べた) |
| --- | --- | --- |
| `example/ip.bgn` の `checkSum` | 2 byte ずつの loop と、`i + 1 < data.length` | 無し (20000) |
| `example/media/opus.bgn` の `isValid` | 先に `frame_count == 0` を false にする | 無し (40000) |
| `example/net_app/redis_resp.bgn` の `isDecimal` | 先に長さ 0 を false にする | 無し (33014) |
| 同じ file の `parseDecimal` | 先に長さ 0 を 0 にする | `parseDecimal('')` だけ。前は範囲の外を読んだ。format からは呼ばれない |

**切る option。** `ebmgen --no-function-check` で、この検査と印を無くす (既定は有効)。EBM は検査を入れる前と同じになる。
検査を付けるはずだった fn には、1 つずつ warning を出す。切ると、次の事は保証されない。

- C、C++、LLVM、Zig (ReleaseFast) は、入力によって範囲の外の memory を読み、0 割りは未定義の動作になる。
- Rust、Rattle、Go、Swift、Odin、Ada などは、止まるか、言語の例外になる。Rattle は abort する。
- Python、Ruby、TypeScript、JavaScript、Lua、PHP などは、`-1` 番目の要素、`undefined`、nil で計算を続ける事がある。

option を ebmgen に置いたのは、印で宣言が変わるかを決めるのが ebmgen で、`ebm2*` の側では切れないためである。
decode と encode の中に直接書いた読みの検査は、この option では切れない。

**確かめ方。**

- `src/test/function_checks.bgn` (名前が `safe_` と `fails_` の fn、69 入力) と `test/function_checks/run.py`
  (名前と印が合うか。example/ と src/test に新しく印の付く fn が無いか)。
- `test/function_checks/fuzz.py`: 「安全」とした判定の誤りを探す。入力を変えながら Python で decode し、fn を全部呼んで、
  生成した error 以外の例外が出れば誤りである。2027-01-02 は 328 source、decode の成功 14804 回で 0 件。
  検査を切ると、同じ道具が 7 source で 20 件見つける。

**float の比較。** NaN があると `f < g` も `f >= g` も偽になる。だから float (と、型が決まっていない generic の引数) の
大小の比較が偽だった事からは、逆の比較が真だとは考えない。同じ条件の `else` の field は今まで通り安全とする。
前はここを誤り、`if f < g: return 0` の後で `if f >= g:` の枝の field を読む fn に印が付かず、C は decode した NaN で
null pointer を読んだ。

**これが意味しない事。**

- 手で組み立てた object で安全、という意味ではない。条件の field と中身が食い違う object
  (`has_mask` が 1 で mask が無い、`[4]u8` に 3 つの要素) では、印の無い fn も言語の例外や panic になる事がある。
- 計算の結果が型に収まる、という意味ではない。

### この仕組みを使う予定の物

rust の、bit field への代入の失敗 (`a01b18690`) も、同じ印で伝える。

## 代替案

- **宣言に書かせる** (`fn f() -> u64 or error`): 失敗しうることが宣言で分かる。文法が増え、今ある .bgn を書き換えることになるので退けた。
- **`bool` の fn の assert も失敗に揃える**: 規則は 1 つになる。`isUTF8(data) == true` のような検証の fn の意味が変わるので退けた。
- **`is_error(f(x))` で受けられるようにする**: 回復が書ける。「T、または失敗」の型が全 backend に要るので退けた。
- **例外の言語では引き出さない**: 一時変数が減る。EBM の形が言語で変わるので退けた。

## 関連

- `0033-assert-context-dependent-lowering.md` (追記の「`bool` 以外は生成時の error」を、この ADR が置き換える)
- `docs/draft/failing_functions.md` (案の時の比較と測定)
