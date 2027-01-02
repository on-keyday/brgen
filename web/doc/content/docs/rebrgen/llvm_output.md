---
title: "LLVM の出力を使う"
weight: 21
---

# LLVM の出力 (ebm2llvm) を使う

`ebm2llvm` が書く LLVM IR (`.ll`) の使い方をまとめる。

## 生成と呼び出し

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2llvm -i frame.ebm -o frame.ll
clang -O2 frame.ll main.c -o main
```

format は `%struct.<Format>` になり、次の関数を持つ。0 が成功、0 以外が失敗。

```c
typedef struct { uint8_t* data; size_t limit; size_t offset; } Stream; /* %Stream: limit は decode で長さ、encode で容量 */
int Frame_decode(void* self, Stream* in);
int Frame_encode(void* self, Stream* out);
```

C の側に struct の定義は無い。大きさの分かる場所 (0 で埋めた十分な大きさの領域) を `self` に渡す。
field は getter / setter (`Frame_get_<f>`、`Frame_set_<f>`) で読み書きする。

## union の tag

union (`match` の case ごとに違う field) を持つ struct には、union ごとに 1 byte (case が 255 を
超えれば 2 byte) の tag が有り、decode と setter が書いた case (1 から、0 は無し) を覚える
(ebm2c の `case_of_*` と同じ、ADR 0069)。

- encode は、条件の選ぶ case と tag が違えば失敗する (`the union holds another case than its
  condition chooses`)。条件の field を decode や setter の後で変えた時に、他の case の byte を
  書いて成功する事は無い。
- getter は、条件が成り立ち tag も一致する時だけ値を返す。
- setter は、tag が別の case なら union を 0 にして tag を書く。
- どの case にも field の無い union には tag を付けない。
- 置き場所: struct の先頭から続く 1 / 2 byte の整数の直後 (alignment の隙間)。

tag の分、struct は大きくなる (example/ の 42 file の 125 struct、合計 1176 byte、中央値 8、最大 32)。
getter と setter の形は変わらない。tag を読む分だけ遅くなる: union の入れ子ばかりの
`nested_match_field` で decode / encode が 3 割ほど、他の 4 つの format では 5% ほどまで。

`--omit-union-tag` は tag を付けない。encode と getter は条件で case を選び、他の case の値は
気付かれない。ただし case を state (state variable、それを取る getter) が選ぶ union は tag を残す:
getter は state でなく union の持つ case を見る (ADR 0089)。
