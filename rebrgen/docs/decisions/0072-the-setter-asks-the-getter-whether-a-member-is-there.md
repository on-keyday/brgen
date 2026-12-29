# セッターは、書き込む先の member があるかをゲッターに聞く (IS_PRESENT)

## 日付

2026-12-29

## 判断

`data :[inner.n]u8` の `inner` が `if` や `match` の中にある時、`data` のセッターは長さを `inner.n` に書く。書く前に、`inner` の値が本当に入っているかを確かめ、無ければ失敗を返して object を変えない。
そのために、EBM に式 `IS_PRESENT` を 1 つ足す。「この property のゲッターが値を返すか」を表す。

## 動機

- 前の条件は tag だけを見ていた (`kind == 1 || kind == 2`)。tag が 1 でも、`inner` をまだ誰も入れていない object はありうる。その時ゲッターは nil / None / NULL を返し、セッターはそれを確かめずに書いて落ちた。
- 失敗を返すセッターが、ある場合だけ落ちるのは、同じ .bgn からどの言語でも同じ動きの code を作る (write once generate any language code) 事に反する。
- 値が入っているかは言語の持ち方で決まる。ゲッターはもう tag と値の両方を見ているので、同じ判断を 2 か所に書かず、ゲッターに聞く。

## 具体例

```
format UnionMemberLength:
    kind :u8
    if kind == 1:
        inner :Inner
    elif kind == 2:
        inner :Inner
        extra :u8
    data :[inner.b]u8
```

```go
if !(u.Inner() != nil) { return false }   // 前: kind が 1 か 2 か
if len(v) > 255 { return false }
(*u.Inner()).B = uint8(len(v))
```

- 式: `target_expr` は property への MEMBER_ACCESS、`lowered_expr` は tag の条件 (`available(inner)` と同じ物)。種類の番号は列挙の末尾に足した。
- 作る所: `src/ebmgen/transform/array_setter.cpp`。長さの式が通る member ごとに 1 つ作り、外側から `&&` で並べる (`deep.inner.b` なら `deep`、`deep.inner` の順)。長さの上限を見る前、何も書く前に確かめる。
- 書き方: `default_codegen_visitor/visitor/Expression_IS_PRESENT_class.hpp`。言語は設定を 1 つ書く。
  - `getter_presence_test`: ゲッターの呼び出しの後ろに付ける物 (`" != nil"`)。
  - `recursive_getter_presence_test`: 再帰の struct で、ゲッターが「arm の中の pointer への pointer」を返す言語が使う。arm はあるが pointer が空、という場合がある。
  - `is_present_visitor`: 全部を自分で書く。
  - MEMBER_ACCESS の hook がゲッターの結果から値を取り出す言語 (`*p`、`.?`、`unwrap`) は、`getter_as_option` と同じ id の式では取り出さない。

### 言語ごとの書き方

| 言語 | ふつうの struct | 再帰の struct |
|---|---|---|
| Go、Python、Java、Kotlin、Scala、Ruby、Lua、PHP、Dart、Swift、C#、TypeScript、Zig | ゲッターの値 | ゲッターの値 |
| C、C++、Rust (ebm2rattle も同じ hook) | ゲッターの値 | ゲッターの値と、その先の pointer |
| Hike、LLVM | tag の条件 | ゲッターの値 (Hike は、その先の pointer も) |

- Hike と LLVM は arm を値で持つ。tag が選んだ struct は必ずあるので、tag の条件で正しい。再帰の struct だけは pointer で、空がありうる。
- hook の無い言語 (tag の条件になる): Wuffs、P4、Z3、ebm2rmw。
  - Wuffs、P4、Z3 は配列のセッターを出さない。
  - ebm2rmw は、どの arm にも object の中に場所がある。

### copy をしない事

- ゲッターを使うのは、結果が pointer か参照の時 (merge_mode が STRICT_TYPE) だけ。値の型の optional を返すゲッターでは tag の条件にする。
- Rust は property を読む時に `clone()` を付ける。IS_PRESENT の途中の property (`deep.inner` の `deep`) では付けず、参照のまま次のゲッターを呼ぶ。

### arm が property より狭い時 (2026-12-29 に追加)

union の property の型は arm の型の中で一番大きい物 (COMMON_TYPE)。前は、選ばれた arm が狭いと、セッターは値を arm の型に cast して書き、上の bit が黙って落ちた (Zig は Debug で `@intCast` が trap した)。

- 今は、その arm の分岐の始めに `if <値が arm の型に入らない> { return FAILED }` を置く。bit field のセッター (`transform/bit_holder.cpp`) と同じ形の、ふつうの `if`。ENCODE_INT_RANGE は使わない。
- 作る所: `src/ebmgen/transform/derive_property.cpp` の `setter_arm_range_check`。
- 確かめるのは、外れうる側だけ。符号なしは上だけで、符号ありは下と上を見る。符号ありの値を符号なしの arm に入れる時は 0 未満を見る。
- float (f64 の property、f32 の arm) は encode と同じ。有限の値が f32 で無限大になる時だけ拒む。
- 型が同じ arm には何も出さない。
- 前の `INIT_CHECK` より前に置く。拒んだ値は何も書かず、arm も切り替えない (Go の interface、Rust の enum、Python の struct の object を作らない)。
- 拒み方は各言語のセッターの失敗と同じ:
  - `false`、`Err`、`FAILED`。
  - Python は `ValueError` で、`<名前>: the value does not fit in the field that the current values select` と言う。
- `--no-encode-range-check` には従わない。bit field のセッターと同じ。
- ゲッターは変えない。arm の値を property の型に広げるだけで、example/ では符号の違う組 (USIZE の property に符号ありの arm など) は無い。
- 試験: `test/setter_arm_range/run.py`。C、LLVM、Go、Rust、Python、Ruby、Lua、PHP、TypeScript、Zig (Debug と ReleaseFast) で、300 を u8 の arm に、-129 を i8 に、1e39 を f32 に入れる。

## これは X を意味しない

- `available(inner)` の意味は変わらない。.bgn に書いた `available` は、今までどおり tag だけを見る。
- セッターは、無い `inner` を作らない。先に `inner` を入れてから `data` を入れる。
- 正常に decode した object では、tag が選ぶ member は必ず入っているので、動きは変わらない。
- TypeScript は arm を形だけの object で持つ。tag を別の arm に変えた後も、残った中身が今の arm の `inner` として読める事がある。ゲッターも「ある」と返すので、IS_PRESENT も同じ答えになる。

## 代替案

EBM の既にある物を使い回せないかを先に見た。

- `AVAILABLE`: 言語は `lowered_expr` (tag の条件) だけを書く。同じ種類で意味を変えると、.bgn の `available` まで変わる。
- `INIT_CHECK` (union_get): 文なので、条件の中や `&&` に置けない。ゲッターの「無い」を返す文を書く物で、セッターの失敗ではない。`deep.inner` のように別の format の union では、対象も書き直す必要がある。
- `OPTIONAL_OF` / `ADDRESS_OF`: 値から optional や pointer を作る式で、逆の「値があるか」を聞けない。
- `IS_ERROR`: encoder / decoder の返り値だけを見る。
- `DEFAULT_VALUE` との比較 (`getter == nil`): 再帰の struct の空の pointer が分からない。Rust では型の比較 (`PartialEq`) が要る。

ほかの案:

- 各言語の代入の hook で見る: 同じ判断が言語の数だけ増え、「何も書く前に確かめる」順を各言語で守る事になる。
- 無ければ作る: 失敗する代わりに空の `inner` を作ると、入れていない値 (`a = 0`) が黙って書かれる。
