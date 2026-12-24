# union を 1 つの整数に畳むのは、各 arm が整数 1 つのときだけ

## 日付

2026-12-24

## 判断

bit field と union をまとめて 1 つの整数 (storage word) に畳む `PREFIXED_UNION_PRIMITIVE` は、
union の全 arm が「整数 field を 1 つ持つ」か「field を持たない」場合に限る。それ以外は
`PREFIXED_UNION_COMPOSITE` とし、backend は field を個別に持つ。判定は ebmgen
(`transform/bit_holder.cpp`) で行う。

## 動機

- **write once generate any language code**。ebm2go と ebm2rust は `PRIMITIVE` を「arm は数 1 つ」と
  読んで描画していたが、ebmgen は arm の中身を見ずに付けていた。backend ごとに条件を足すより、
  IR の名前どおりの意味にそろえる方が、言語が増えても同じ誤りを繰り返さない。
- 誤った値を無言で返すのを防ぐため。arm に field が 2 つあると、どちらの accessor も word 全体を
  読み書きし、後から書いた方だけが残る。

## 具体例

```
format T:
    sel :u4
    if sel == 0:
        a :u4
    else:
        p :u6
        q :u6
    c :u8
```

`sel` と union の合計は 16 bit なので以前は `uint16` 1 つに畳まれ、`p` と `q` が同じ 12 bit を指した。
今は `sel` と union を別々に持つ。else が `b :u12` だけなら、これまでどおり畳む。

次の arm も畳まない。

- byte 列 (`a :u4  x :[3]u8`): 配列は整数に cast できない。
- 入れ子の struct や、内側の分岐を持つ arm。
- 浮動小数点数。

影響 (2026-12-24, `example/` と `src/test/` のうち変換できる 298 file):

| | |
| --- | --- |
| IR が変わる file | 7: `can`, `dccp`, `elf`, `http2`, `mqtt`, `complex_case`, `partial_bit_union` |
| 生成物が変わる言語 | ebm2go, ebm2rust, ebm2p4 |
| go / rust で変わる file | `dccp`, `mqtt`, `partial_bit_union` |

この 3 file の go / rust の生成物は、以前は compile できないか、生成に失敗していた。

## これは X を意味しない

- **生成 code の API が変わらない、という意味ではない。** 畳まれなくなった format では、同じ word に
  いた field の accessor が普通の field になる。Go の `dccp` では `Type()` / `SetType()` が field `Type` になる。
- **畳むのをやめる判断ではない。** QUIC の VarInt のように各 arm が整数 1 つの union は今後も畳む
  (0041)。
- **wire 上の byte は変わらない。** 変わるのは値をメモリ上でどう持つかだけで、読み書きの bit 位置は
  `transform/bit_fields.cpp` が別に決める。
- **`COMPOSITE` を畳めない、と決めたわけではない。** 複数 field の arm を word 内の位置つきで畳むことは
  可能だが、今は対応する backend がない。

## 代替案（あれば）

- **ebm2go と ebm2rust がそれぞれ arm を調べて畳まない**: 却下。同じ条件を backend の数だけ書くことになり、
  書き忘れると誤った値を無言で返す。
- **arm の field ごとに word 内の offset を IR に持たせる**: 却下ではなく保留。EBM の構造の変更が必要で、
  節約できるのは数 byte。必要になった時点で検討する。
