# union の field への代入は、条件が選ぶ arm を作ってその field に書く

## 日付

2026-12-27

## 判断

ebmgen が、代入を次の形に下ろす (`convert_union_store`、convert/statement.cpp)。

1. 値を先に 1 回だけ計算する。値が同じ union を読んでいても良い。
2. union の条件を順に見て、選ばれた arm の中で
   - その arm (と、外側の arm) が無ければ作る。INIT_CHECK の `union_set` で、setter が使う
     物と同じ。既にその arm なら、中の他の field は残る。普通の decode の `union_init_decode`
     は使わない: 新しい arm を作る意味で、llvm と zig では前の代入を消す。
   - arm の field に代入する。整数は field の型に変換する。
3. member を持つ arm が選ばれていなければ error (「x is not present」)。arm の型が値と
   合わない時も同じ。

`x += v`、`x[i] = v`、`x.y = v` も同じ形にする。`x += v` の計算は、全部の arm が収まる型で行う。

- 代入できるのは `fn decode` と `fn encode` の中だけ。他の fn は error を返せないので、生成時の
  error にする。
- どの言語も、この為の新しい形を要らない (INIT_CHECK、IF、ASSIGNMENT だけ)。

## 動機

`if` や `match` の中の field (union の member) には、自分の置き場所が無い。EBM では条件を見て
値を返す getter (PROPERTY_DECL) になる。`fn decode` の中の `x = v` は、この getter を代入の先に
した ASSIGNMENT に変換されていて、arm を作る所もどこにも無かった。その結果は言語ごとに違い、
生成時の内部 error (「no available writer」)、compile error、実行時の nil 参照になっていた。
試した 13 言語で動いていたのは、代入を setter に渡す python だけだった。

## 代替案

- **setter を呼ぶ**: 失敗を返す形が言語ごとに違い、`x[i] = v` のような一部への代入には使えない。
- **各生成器で getter への代入を直す**: 同じ条件の扱いを 17 回書く事になる。

## 影響

- union の条件が arm の中の field を読む時、go は INIT_CHECK の変数が見える範囲を数え、範囲の外
  では arm を直接読む (無ければ 0 の値)。
- 条件の field (tag) を後から変えると、前の arm の値は残るが、getter からは見えない
  (今までの decode と同じ)。
