---
title: "C の出力を使う"
weight: 9
---

# C の出力 (ebm2c) を使う

`ebm2c` が書く C の code を、利用者の program から使うための約束をまとめる。
生成された header の comment にも同じ事を書いている。

## 出力の形

| `--output-mode` | 中身 | 使い方 |
|---|---|---|
| `header-only` (既定) | 型、宣言、関数の定義 | 1 つの `.c` だけで include する(関数は static でないので、2 つの `.c` で include すると link で重なる)。`--specifier=static` を付ければ何度でも include できる |
| `header` | 型と宣言 | format を使うすべての `.c` で include する |
| `source` | 関数の定義 | `--include-header=<header の名前>` を付けると、先頭で `#include "<header>"` を書くので、そのまま 1 つの `.c` として compile できる |

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2c -i frame.ebm --output-mode=header -o frame.h
ebm2c -i frame.ebm --output-mode=source --include-header=frame.h -o frame.c
```

## decode

`<format>_decode(<format>* self, DecoderInput* input)` は、成功で 0、失敗で 0 以外を返す。
`DecoderInput` の member:

| member | 要る時 | 約束 |
|---|---|---|
| `data`, `data_end`, `offset` | いつも | 入力の byte 列。decode は `offset` から読み、読んだ分だけ進める |
| `append` | 長さが前に分からない vector、`input.map` の field | 要素を 1 つ足す。0 以外を返すと decode は失敗する |
| `reserve` | (なくてもよい) | 長さが分かる vector の領域を先に作る(`size` 個以上、前の要素は残す)。NULL なら `append` が伸ばす。`input.map` の field は、これがあると 1 回で作り、無いと 1 byte ずつ `append` する(約 6 倍遅い)。入力から読んだ個数は、残りの byte 数を超えた分は頼まない。失敗した時に途中まで伸ばしていてもよい(その vector は `free_input` か `<format>_free()` で解放される) |
| `can_read` | (なくてもよい) | `num_bytes` が読めるなら 0 以外。NULL なら `data_end` までを見る。届いた分だけで decode を試す時に、足りなかった大きさを知るのに使える |
| `allocate` | 自分を含む format | 1 つの struct の領域 |
| `free_input` | 失敗した decode の後始末 | 下の「解放」。NULL なら decode は何も解放しない |
| `set_last_error` | (なくてもよい) | 失敗の理由の文 |

失敗した時、それより前に読んだ field は struct に残る(例えば長さを読んだ所で、上限を超えていないかを見られる)。

## 解放の約束

- `<format>_free()` は、成功した decode の後にも、失敗した decode の後にも呼んでよい。失敗の後は、それまでに作った物を解放する。
- `FreeFunctionInput.free` には struct のすべての vector が来る。**入力を指す byte の vector も来る**
  (`[n]u8` や `[..]u8` は写さずに読むので、入力の buffer の中を指す)。これは decode が成功しても失敗しても同じ。
  handler は、自分の `append` / `reserve`(または自分)が確保した物だけを解放する。例えば入力の buffer の範囲にある pointer は飛ばす。
  長さ 0 の vector は、入力の終わりのすぐ後ろ (`data_end`) を指す事がある(その時 `capacity` は 0)。
- `<format>_free()` は入力の buffer を解放する前に呼ぶ(handler が pointer を入力の範囲と比べるため。先に解放すると、比べた結果が当てにならない)。
- 確保したが、まだ struct に入れていない物(vector に入れる前の要素、`input.map` の下書き)は、decode が失敗した時に decode 自身が `DecoderInput.free_input` で解放する。`free_input` を設定しないと、それは漏れる。
- 確保が失敗した時に漏れや二重の解放が無い事は `rebrgen/test/c_fail_sweep/run.py` で見ている(n 番目の確保を失敗させて decode と encode を繰り返す。`--all` ですべての入力)。
- `<format>_decode()` は始めに struct を 0 にする。前の decode が確保した物は解放しないので、同じ struct に 2 回 decode する時は、間に `<format>_free()` を呼ぶ。

handler は自分の `FreeFunctionInput` を受け取るので、`FreeFunctionInput` を先頭の member に持つ struct を作れば、入力の範囲のような自分の情報を持たせられる(`DecoderInput` の handler も同じ)。

そのまま使える例(この節の code は試験 `rebrgen/test/c_free_contract/run.py` で build して動かしている):

<!-- c_free_example begin -->
```c
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
/* the generated header comes before this */

/* The handlers get the FreeFunctionInput and the DecoderInput that we pass: each is the first
   member of a struct of ours, which also knows the input buffer. */
typedef struct {
    FreeFunctionInput base; /* first */
    const uint8_t* input_begin;
    const uint8_t* input_end;
} MyFree;

typedef struct {
    DecoderInput base; /* first */
    MyFree free;
} MyDecoder;

/* frees only what my_append and my_reserve made: a vector of bytes may point into the input,
   and one of no bytes may point just after its end (capacity 0: my_reserve made none of those) */
static void my_free(FreeFunctionInput* self, VECTOR_OF(void)* vector, size_t elem_size) {
    MyFree* f = (MyFree*)self;
    const uint8_t* p = (const uint8_t*)vector->data;
    (void)elem_size;
    if (!p || vector->capacity == 0 || (p >= f->input_begin && p < f->input_end)) {
        return;
    }
    free(vector->data);
}

static void my_deallocate(FreeFunctionInput* self, void* p) {
    (void)self;
    free(p);
}

static int my_reserve(DecoderInput* self, VECTOR_OF(void)* vector, size_t size, size_t elem_size) {
    (void)self;
    if (vector->capacity >= size) {
        return 0;
    }
    if (elem_size && size > SIZE_MAX / elem_size) {
        return -1;
    }
    void* data = realloc(vector->data, size * elem_size);
    if (!data) {
        return -1;
    }
    vector->data = data;
    vector->capacity = size;
    return 0;
}

static int my_append(DecoderInput* self, VECTOR_OF(void)* vector, const void* elem, size_t elem_size, const char* type) {
    (void)type;
    if (vector->size == vector->capacity && my_reserve(self, vector, vector->capacity ? vector->capacity * 2 : 8, elem_size) != 0) {
        return -1;
    }
    memcpy((uint8_t*)vector->data + vector->size * elem_size, elem, elem_size);
    vector->size++;
    return 0;
}

static void* my_allocate(DecoderInput* self, size_t size) {
    (void)self;
    return calloc(1, size);
}

/* a decoder over buf[0..len); my_free knows the same range */
static void my_decoder(MyDecoder* d, const uint8_t* buf, size_t len) {
    memset(d, 0, sizeof *d);
    d->free.base.free = my_free;
    d->free.base.deallocate = my_deallocate;
    d->free.input_begin = buf;
    d->free.input_end = buf + len;
    d->base.data = buf;
    d->base.data_end = buf + len;
    d->base.append = my_append;
    d->base.reserve = my_reserve;
    d->base.allocate = my_allocate;
    d->base.free_input = &d->free.base; /* what a failed decode frees itself */
}
```
<!-- c_free_example end -->

使い方(`Frame` は format の名前):

```c
MyDecoder d;
my_decoder(&d, buf, len);
Frame frame;
int res = Frame_decode(&frame, &d.base);
/* ... use frame if res == 0 ... */
Frame_free(&frame, &d.free.base); /* also when res != 0; before buf is freed */
free(buf);
```

## encode

`<format>_encode(<format>* self, EncoderInput* input)` は `data` の `offset` から書く。

| member | 約束 |
|---|---|
| `data`, `data_end`, `offset` | 出力の buffer |
| `emit` | byte の vector をまとめて書く所だけで呼ばれる。整数、bit、`input.map` の field は `data` に書くので、`emit` だけでは書けない format がある |
| `grow` | `EBM_C_ENCODER_GROW` を定義した file でだけ使われる。空きが足りない時に buffer を大きくする(すべての byte を残す) |
| `reserve`, `free_input` | 他の field の byte 列から読む field (`input = data`) を持つ format の encode で要る |

## 失敗の知らせ

decode と encode は、失敗した所で 1 つの `struct EbmError` を作る(ADR 0074)。

```c
struct EbmError {
    int kind;         /* EBM_ERROR_* (下の表) */
    const char* text; /* "Format.field: 何が起きたか"。名前は .bgn の物 */
    size_t offset;    /* 失敗した読み書きの始まり。(size_t)-1 は分からない */
    uint64_t value;   /* 下の 3 つの時だけ。他は 0 */
};
```

- 既定では `text` だけが `set_last_error` に渡る(`set_last_error` が NULL なら何もしない)。
- 生成された header を最初に include する前に `EBM_EMIT_ERROR_INFO(info)` を定義すると、それが `const struct EbmError*` を受け取る。`input`(`DecoderInput*` か `EncoderInput*`)もその場で見える。
  `struct EbmError` はその header の中で定義されるので、先に `struct EbmError;` と前方宣言した関数を呼ぶ形にする:

  ```c
  struct EbmError;
  static void on_error(const struct EbmError* e);
  #define EBM_EMIT_ERROR_INFO(info) on_error(info)
  #include "frame.h"
  static void on_error(const struct EbmError* e) { /* e->kind, e->text, ... */ }
  ```
- `EBM_NO_ERROR_TEXT` を定義すると、文は program に入らず `text` は `""` になる(`kind`、`offset`、`value` はそのまま)。小さな機器で文の分の容量を省く時に使う。
- この 2 つは `.c` の file ごとに効く。`--output-mode=source` の file で失敗が起きるので、定義はその file(か、それが include する header の前)に置く。

| `kind` | 値 | 意味 |
|---|---|---|
| `EBM_ERROR_UNSPECIFIED` | 0 | 確保の失敗(`allocate`、`append`、`reserve` が失敗した)、または要る handler が設定されていない |
| `EBM_ERROR_SHORT_INPUT` | 1 | 入力が終わった。byte が届けば decode できるかもしれない |
| `EBM_ERROR_INVALID` | 2 | 入力の値が .bgn の check、`error()`、条件に合わない。byte を足しても直らない |
| `EBM_ERROR_VALUE` | 3 | encode: 値が bit 数に収まらない、.bgn の check に合わない、union の case が無い、vector の要素数が長さと違う |
| `EBM_ERROR_SHORT_OUTPUT` | 4 | encode: 出力の buffer が足りない(`grow` は `EBM_C_ENCODER_GROW` の時だけ使う) |
| `EBM_ERROR_UNSUPPORTED` | 5 | 生成された code がまだできない事(例えば byte の境界に無い読み書き) |

`value` が入るのは次の 3 つ:

| 文 | `kind` | `value` |
|---|---|---|
| `Format.field: input ends` | `SHORT_INPUT` | 読もうとした byte 数(`offset` からこれだけ要る) |
| `Format.field: output full` | `SHORT_OUTPUT` | 書こうとした byte 数 |
| encode で vector の長さが合わない(`the number of elements does not match its length` など) | `VALUE` | vector が持っている要素の数 |

試験 `rebrgen/test/c_error_info/run.py` が、この 3 つの使い方(`EBM_EMIT_ERROR_INFO` あり、それに `EBM_NO_ERROR_TEXT`、どちらも無し)で、種類と文を見ている。
