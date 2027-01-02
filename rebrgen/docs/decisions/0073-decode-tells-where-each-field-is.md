# decode した項目が入力のどこから来たかを知らせる口 (`--trace`)

## 日付

2026-12-29

## 状態

決定 (2026-12-30)。ebm2ts にある。他の生成器は `--trace` を断る。文中の「見込み」は、動かして確かめていない事。

## 判断

生成器に option `--trace` を足す。付けた時だけ、decode が、項目を読み始めた時と読み終えた時に、利用者が渡した
object を呼ぶ。付けない時の出力は今と 1 byte も変わらない。encode には何も足さない。

ebm2ts での形 (生成した file が `DecodeTrace` を export する):

```ts
export interface DecodeTrace {
    /** a format begins; value is the object that decode fills */
    enter(type: string, value: object, at: number): void;
    /** a field (name) or an element of an array (index) begins */
    begin(name: string | number, type: string, at: number, bit: number, lsb: boolean, source?: string): void;
    /** the field or the element that began last is read */
    end(value: unknown, at: number, bit: number): void;
    /** the format that was entered last is read */
    leave(at: number): void;
}
T_decode({ view, offset: 0, trace });   // trace は省ける。省けば何も呼ばない
```

- 呼び出しは括弧のように入れ子になる。`enter` / `leave` は format、`begin` / `end` は項目と配列の要素。
  項目が format なら、`begin("header")` と `end` の間に、その format の `enter` ... `leave` が入る。
- `at` は入力の先頭からの byte、`bit` はその byte の中で既に使われた bit の数 (0 から 7、読む順)。
  `lsb` は、その byte を下の bit から使うか。byte の境目では `bit` は 0。
  範囲は [begin の (at, bit), end の (at, bit))。
- 入力の先頭は、最初に渡した reader の `view` の先頭。`offset` が 0 でなければ、その値から始まる。
- `name` は .bgn の名前。名前の無い項目 (`:"ab"`) は `""`。無名の項目が複数ある時は、`at` と `bit` で区別する。条件の中の項目も、生成物の中の入れ物 (`field157`) でなく
  .bgn の名前で来る。配列の要素は 0 からの番号。
- `type` は生成した code での名前 (`Header`、`Kind`)。整数などは .bgn の書き方 (`u16`)、配列は
  `[]` + 要素。format と enum の名前は、そのまま生成した file の export の名前。

## 例

```
format In:
    x :u4
    y :u12
format T:
    n :u8
    e :[n]In
    i :In(input = input.subrange(2))
```

入力 `01 12 34 56 78`:

```
enter T 0
  begin n u8 0.0          end 1  1.0
  begin e []In 1.0
    begin 0 In 1.0
      enter In 1
        begin x u4 1.0    end 1      1.4
        begin y u12 1.4   end 0x234  3.0
      leave 3
    end {x,y} 3.0
  end [..] 3.0
  begin i In 3.0          <- subrange の中でも 3 (0 ではない)
    enter In 3 ... leave 5
  end {x,y} 5.0
leave 5
```

## 失敗した時

decode が失敗すると、開いている `begin` と `enter` の `end` / `leave` は**来ない**。失敗を知らせる呼び出しは足さない。

- 開いたままの列が、そのまま「どこで止まったか」の path になる (`T.e[1].y`)。
- 途中までの値は `enter` で受けた object にある。読み終えた項目は `end` で値も来ている。
- 例外の言語でも、error を返す言語でも同じ意味になる (早く return するだけ)。

path が項目を指さない失敗が 2 つある。項目の後の条件 (`:u8(x == 1)`) の失敗は、`end` の後に起きる。
subrange が入力に収まらない失敗は、その項目の `begin` の前に起きる。どちらも、開いている format と、最後に
`end` した項目までは分かる。

誤りそのものも、種類、path、offset を持つ (ADR 0074)。`offset` はこの口の `at` と同じ数え方 (入力の先頭からの byte)
なので、そのまま比べられる。`input = data` の中だけは違う: この口の `at` は data の中の位置、誤りの `offset` は、
分かる時は入力の中の位置。

## 端の場合

| 場合 | 決め |
| --- | --- |
| subrange、入力の先頭からの offset の subrange | 入力の先頭からの位置。戻る事も、重なる事もある |
| `input = data` (ADR 0070) | `begin` の `source` に `data` が入り、その中の位置は data の byte 列の先頭から数える。data は読んだ後に書き換えられた物かも知れず、入力の位置に直せるとは限らないため。書き換えない format なら、利用者は項目 data の `begin` の `at` を足せばよい |
| peek の項目 (`:u8(input.peek = true)`) | 今は ebmgen が断る。出来るようになるまで `--trace` も断る |
| byte 列 (`[n]u8`) | 要素ごとの呼び出しは無い。項目の範囲だけ |
| 他の配列 | 要素ごとに `begin(番号)` / `end`。番号は、生成した file の中の補助の関数が数える |
| 終わりの印が 1 byte の byte 列 (`s :[..]u8` と `:"\0"`) | 配列の範囲は印の byte も含む。印の項目の `begin` は来ない |
| byte の境目から始まらない配列 | 要素ごとの呼び出しは無い。配列全体の範囲だけ |
| `lsb` | byte の途中 (`bit` が 0 でないか、項目が byte の途中で終わる) の時だけ意味がある |
| byte の境目に無い bit の群の中の format | 値を 1 つの整数から作るので `enter` は無い。項目の範囲だけ |
| 自前の `fn decode` を持つ format | 項目の `begin` / `end` は来ない (代入で値を作るため)。`enter` / `leave` の範囲と object だけ |
| 失敗の後 | reader は使い直さない (今と同じ) |

## 作り方

EBM は変えない。判断は共有の visitor、綴りは言語、と分ける。

共有の `Statement_READ_DATA` が決める事:

- どの READ_DATA が項目か。target が `self` の項目そのもの (union の中も) なら項目、配列の lowering の中で要素の型を
  読む物なら要素。一時の buffer を読む物はどちらでもなく、何も出さない。
- 名前、型、大きさ (固定なら bit 数)、peek か、`lsb`。

言語が Visitor の knob に入れる物は 1 つ:

```cpp
// --trace: how the language writes the calls around the read of a field or of an element of an array
struct TraceSpelling {
    begin, end   // 引数を受けて、その言語の文を返す関数
};
std::optional<TraceSpelling> trace_spelling;
```

`enter` / `leave` は decode の関数の始めと終わりに 1 つずつなので、関数を書く言語の側が書く。

flag は `--no-encode-range-check` と同じく共有の option に置く。`trace_spelling` の無い生成器は
`--trace is not supported by ebm2X yet` で断る。黙って無視しない。subrange の reader を作る所は、
新しい reader に `trace` と始まりの位置を渡す (各言語の subrange の wrapper の中で 1 行)。

**bit の位置**。bit の群は、最初の項目の所で何 byte かを先に読むので、2 つ目からの項目では reader の offset は
もう先に進んでいる。そこで、reader に「前の項目が終わった bit」を持たせ、それが byte の途中ならそこから、
byte の境目なら offset から始める。大きさが固定の項目の終わりは、始まり + 大きさ。

## 他の言語

口の 4 つの呼び出しは、object、番号、byte と bit だけで出来ている。Go なら interface、Rust なら trait、
Python なら 4 つの method を持つ object になる (見込み)。違いは 2 つある。

- 入力が stream (Go の `io.Reader` など) の言語は、今の位置を自分では知らない。数える reader で包む。
- `end` の value は、型の付いた言語では「何でも入る型」になる。値を要らないとする言語は、`enter` で渡した
  object と名前から読めばよいので、`value` を省いた形にしてよい。

## これは X を意味しない

- encode の trace ではない。
- 速さの約束ではない。`--trace` で作った code は、trace を渡さなくても、項目ごとに 1 回、有無を見る。
  速さが要る利用者は付けずに作る。
- 型の情報 (reflection) ではない。decode が通った所の事だけを知らせる。

## 代替案

1. **項目ごとに `field(obj, name, start, end, bit, bits)` を 1 回だけ呼ぶ** (最初の案)。
   読み終えてから 1 回なので、失敗した時に親のどの項目を読んでいたかが分からず、配列の番号と入れ子は別の手段が要る。
2. **位置の表を decode の結果に付ける** (`{ value, positions }`)。大きな入力で、要らない利用者も全部を持つ。
   途中までの値は例外に載せる事になり、言語ごとに形が変わる。上の口があれば、表は利用者が 30 行程で作れる。
3. **読み取りを横から見る** (`ArrayBuffer.slice` を上書きし、`Proxy` で代入を見る)。
   生成 code の書き方に頼るので、最適化で黙って壊れる。bit の位置は取れない。
4. **EBM に trace の文を足す**。全部の生成器が 1 度に同じ物を出せるが、値や型の綴りは結局言語ごとで、trace を
   使わない EBM と 2 種類になる。

## 決めた事 (案のとおり)

1. option の名前は `--trace`、型の名前は `DecodeTrace`。
2. `end` に値を渡す。
3. 名前の無い項目の `name` は `""`。生成物の中の名前 (`field47`) は出さない。
