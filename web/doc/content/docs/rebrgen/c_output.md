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

生成された C は clang の `-Wall -Wextra` で warning を出さない(`example/` のすべてと unictest の C で確かめている。
unictest は `-Werror` で compile する)。この format で使わない helper・写しの関数・定数には `EBM_MAYBE_UNUSED`
(GCC と clang では `__attribute__((unused))`)が付き、使わない引数と値を置くだけの変数には `(void)` が付く。
`.bgn` が書いた式そのものへの warning(`n == n` の `-Wtautological-compare` など)は残る。
GCC の `-Wextra` では、`.bgn` の範囲の端が型の端と同じ時 (`u8` の `0..127` の `0 <=`) だけ `-Wtype-limits` が出る。

## decode

`<format>_decode(<format>* self, DecoderInput* input)` は、成功で 0、失敗で 0 以外を返す。
`DecoderInput` の member:

| member | 要る時 | 約束 |
|---|---|---|
| `data`, `data_end`, `offset` | いつも | 入力の byte 列。decode は `offset` から読み、読んだ分だけ進める |
| `append` | 長さが前に分からない vector、`input.map` の field | 要素を 1 つ足す。0 以外を返すと decode は失敗する |
| `reserve` | (なくてもよい) | 長さが分かる vector の領域を先に作る(`size` 個以上、前の要素は残す)。NULL なら `append` が伸ばす。`input.map` の field は、これがあると 1 回で作り、無いと 1 byte ずつ `append` する(約 6 倍遅い)。入力から読んだ個数は、残りの byte 数を超えた分は頼まない。失敗した時に途中まで伸ばしていてもよい(その vector は `free_input` か `<format>_free()` で解放される) |
| `can_read` | (なくてもよい) | `num_bytes` が読めるなら 0 以外。NULL なら `data_end` までを見る。届いた分だけで decode する時は、これより下の「届いた分だけで decode する」の方が簡単 |
| `allocate` | 自分を含む format | 1 つの struct の領域 |
| `free_input` | 失敗した decode の後始末 | 下の「解放」。NULL なら decode は何も解放しない |
| `set_last_error` | (なくてもよい) | 失敗の理由の文 |

失敗した時、それより前に読んだ field は struct に残る(例えば長さを読んだ所で、上限を超えていないかを見られる)。

## 解放の約束

- `<format>_free()` は、成功した decode の後にも、失敗した decode の後にも呼んでよい。失敗の後は、それまでに作った物を解放する。
- `FreeFunctionInput.free` には struct のすべての vector が来る。**入力を指す byte の vector も来る**
  (`[n]u8` や `[..]u8` は写さずに読むので、入力の buffer の中を指す)。これは decode が成功しても失敗しても同じ。
  **`capacity` が 0 の vector は誰も確保していない**(入力を指す view、配列を借りた view、空の vector)。handler はそれを飛ばし、
  `capacity` が 0 でない物(自分の `append` / `reserve`、または自分が確保した物)だけを解放する。
  view の `data` は入力の中や、入力の終わりのすぐ後ろ (`data_end`) を指す。
- `append` / `reserve` の handler が `capacity` 0 で `data` のある vector を受け取る事は無い(生成された code は view を伸ばさない。
  `rebrgen` の C の試験は、受け取ったら止まる handler で全件を流している)。自分で作った vector を渡す時も、伸ばすなら `capacity` を正しく入れる。
- `<format>_free()` は入力の buffer を解放する前に呼ぶ(`<format>_free()` が入力の byte を読む事がある)。
- 確保したが、まだ struct に入れていない物(vector に入れる前の要素、`input.map` の下書き)は、decode が失敗した時に decode 自身が `DecoderInput.free_input` で解放する。`free_input` を設定しないと、それは漏れる。
- 確保が失敗した時に漏れや二重の解放が無い事は `rebrgen/test/c_fail_sweep/run.py` で見ている(n 番目の確保を失敗させて decode と encode を繰り返す。`--all` ですべての入力)。
- `<format>_decode()` は始めに struct を 0 にする。前の decode が確保した物は解放しないので、同じ struct に 2 回 decode する時は、間に `<format>_free()` を呼ぶ。

handler は自分の `FreeFunctionInput` を受け取るので、`FreeFunctionInput` を先頭の member に持つ struct を作れば、自分の情報を持たせられる(`DecoderInput` の handler も同じ)。

そのまま使える例(この節の code は試験 `rebrgen/test/c_free_contract/run.py` で build して動かしている):

<!-- c_free_example begin -->
```c
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
/* the generated header comes before this */

/* The handlers get the FreeFunctionInput and the DecoderInput that we pass: each is the first
   member of a struct of ours, which can hold our own information. */
typedef struct {
    FreeFunctionInput base; /* first */
    size_t freed;           /* our own information: the number of vectors freed */
} MyFree;

typedef struct {
    DecoderInput base; /* first */
    MyFree free;
} MyDecoder;

/* frees only what my_append and my_reserve made: those have capacity */
static void my_free(FreeFunctionInput* self, VECTOR_OF(void)* vector, size_t elem_size) {
    MyFree* f = (MyFree*)self;
    (void)elem_size;
    if (!vector->data || vector->capacity == 0) {
        return; /* allocated by no one: a view of the input, or empty */
    }
    free(vector->data);
    f->freed++;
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

/* a decoder over buf[0..len) */
static void my_decoder(MyDecoder* d, const uint8_t* buf, size_t len) {
    memset(d, 0, sizeof *d);
    d->free.base.free = my_free;
    d->free.base.deallocate = my_deallocate;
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

<!-- c_example decode_once -->
```c
/* decodes one Frame from buf[0..len): 0 if it is a whole frame */
static int decode_once(const uint8_t* buf, size_t len) {
    MyDecoder d;
    my_decoder(&d, buf, len);
    Frame frame;
    int res = Frame_decode(&frame, &d.base);
    /* ... use frame if res == 0 ... */
    Frame_free(&frame, &d.free.base); /* also when res != 0; before buf is freed */
    return res;
}
```

## encode

`<format>_encode(<format>* self, EncoderInput* input)` は `data` の `offset` から書く。

| member | 約束 |
|---|---|
| `data`, `data_end`, `offset` | 出力の buffer |
| `emit` | byte の vector をまとめて書く所だけで呼ばれる。整数、bit、`input.map` の field は `data` に書くので、`emit` だけでは書けない format がある |
| `grow` | `EBM_C_ENCODER_GROW` を定義した file でだけ使われる。空きが足りない時に buffer を大きくする(すべての byte を残す) |
| `reserve`, `free_input` | 他の field の byte 列から読む field (`input = data`) を持つ format の encode で要る |

## 設定の header

生成された file の動きを変える macro(`EBM_EMIT_ERROR_INFO`、`EBM_C_ENCODER_GROW`、`EBM_NO_ERROR_TEXT` など)は、
1 つの header に書いて、compile の時に名前を渡す:

```sh
cc -DEBM_C_CONFIG_HEADER='"my_config.h"' -c frame.c
```

生成された header は、すべての既定の前にそれを include する(1 つの `.c` の中で 1 回だけ)。
`header-only` でも、`header` と `source` に分けた時(`source` は生成された file なので、他に置き場所が無い)でも、
生成した file を 2 つ以上 include する時でも同じに効く。macro は `.c` ごとに効くので、生成された関数を持つ `.c`
(`source` の file や `header-only` を include する file)には必ず付ける。

## 失敗の知らせ

decode と encode は、失敗した所で 1 つの `struct EbmError` を作る(ADR 0074)。

```c
struct EbmError {
    int kind;          /* EBM_ERROR_* (下の表) */
    int is_encode;     /* 1: input は encode の EncoderInput*。0: decode の DecoderInput* */
    const char* text;  /* "Format.field: 何が起きたか"。名前は .bgn の物 */
    size_t offset;     /* 失敗した読み書きの始まり。(size_t)-1 は分からない */
    uint64_t value;    /* 下の 3 つの時だけ。他は 0 */
    const void* input; /* encode / decode に渡した EncoderInput か DecoderInput */
};
```

- 既定では `text` だけが `set_last_error` に渡る(`set_last_error` が NULL なら何もしない)。
- `EBM_EMIT_ERROR_INFO(info)` を設定の header で定義すると、それが `const struct EbmError*` を受け取る(下の例)。
  `input` から、どの接続(どの呼び出し)の失敗かが分かる。
- `EBM_NO_ERROR_TEXT` を定義すると、文は program に入らず `text` は `""` になる(他の member はそのまま)。
  小さな機器で文の分の容量を省く時に使う。
- `<format>_free()` は失敗しないので、`EBM_EMIT_ERROR_INFO` を呼ばない。

`EncoderInput` / `DecoderInput` を自分の struct の先頭の member にしておけば、`input` をその struct に戻せる
(`MyDecoder` は「解放の約束」の例。その `DecoderInput` も先頭にある):

<!-- c_example my_config -->
```c
/* my_config.h: given with -DEBM_C_CONFIG_HEADER='"my_config.h"' */
struct EbmError;
void on_error(const struct EbmError* e);
#define EBM_EMIT_ERROR_INFO(info) on_error(info)
```

<!-- c_example on_error -->
```c
/* the generated header and the example of the free contract come before this */
typedef struct {
    MyDecoder d; /* first */
    int kind;    /* EBM_ERROR_*, -1: none */
    const char* text;
    size_t need; /* SHORT_INPUT: the bytes from the start that the decode needs */
} ConnReader;

typedef struct {
    EncoderInput out; /* first */
    const char* text;
} ConnWriter;

void on_error(const struct EbmError* e) {
    if (e->is_encode) {
        ConnWriter* w = (ConnWriter*)e->input;
        w->text = e->text;
        return;
    }
    ConnReader* r = (ConnReader*)e->input;
    r->kind = e->kind;
    r->text = e->text;
    if (e->kind == EBM_ERROR_SHORT_INPUT && e->offset != (size_t)-1) {
        r->need = e->offset + (size_t)e->value;
    }
}
```

| `kind` | 値 | 意味 |
|---|---|---|
| `EBM_ERROR_UNSPECIFIED` | 0 | 確保の失敗(`allocate`、`append`、`reserve` が失敗した)、または要る handler が設定されていない |
| `EBM_ERROR_SHORT_INPUT` | 1 | 入力が終わった。byte が届けば decode できるかもしれない |
| `EBM_ERROR_INVALID` | 2 | 入力の値が .bgn の check、`error()`、条件に合わない。byte を足しても直らない |
| `EBM_ERROR_VALUE` | 3 | encode: 値が bit 数に収まらない、.bgn の check に合わない、union の case が無い、vector の要素数が長さと違う |
| `EBM_ERROR_SHORT_OUTPUT` | 4 | encode: 出力の buffer が足りない(`grow` は `EBM_C_ENCODER_GROW` の時だけ使う) |
| `EBM_ERROR_UNSUPPORTED` | 5 | 生成された code がまだできない事(例えば byte の境界に無い読み書き) |

`value` が入るのは次の 4 つ:

| 文 | `kind` | `value` |
|---|---|---|
| `Format.field: input ends` | `SHORT_INPUT` | 読もうとした byte 数(`offset` からこれだけ要る) |
| `Format.field: Input is too short for the fields after the array`(`[..]` の配列の後の field の分が無い) | `SHORT_INPUT` | 配列の前の `offset` から要る byte 数: 残りと足りない分の和。後の field に要素数の決まった配列があると、足りない分は要素の数なので、少なくともこれだけ |
| `Format.field: output full` | `SHORT_OUTPUT` | 書こうとした byte 数 |
| encode で vector の長さが合わない(`the number of elements does not match its length` など) | `VALUE` | vector が持っている要素の数 |

試験 `rebrgen/test/c_error_info/run.py` が、`EBM_EMIT_ERROR_INFO` あり、それに `EBM_NO_ERROR_TEXT`、どちらも無し、
設定の header(生成した file 2 つ、`header` と `source`)で、種類、文、`input` と `is_encode` を見ている。

## 届いた分だけで decode する

byte が少しずつ届く時(socket など)は、届いた分で decode を試し、`SHORT_INPUT` なら待つ。
`offset + value` が、decode の始まりから要る byte 数なので、それだけ届くまで次の decode を試さなくてよい
(上の `on_error` の `need`)。`can_read` は要らない。

<!-- c_example try_frame -->
```c
/* 1: a frame is decoded; 0: wait until r->need bytes have come; -1: broken (r->text) */
static int try_frame(ConnReader* r, const uint8_t* buf, size_t len, Frame* frame) {
    my_decoder(&r->d, buf, len);
    r->kind = -1;
    r->text = NULL;
    r->need = 0;
    if (Frame_decode(frame, &r->d.base) == 0) {
        return 1;
    }
    Frame_free(frame, &r->d.free.base); /* also after a failure */
    return r->kind == EBM_ERROR_SHORT_INPUT && r->need > len ? 0 : -1;
}
```

- 失敗した decode の前に読めた field は struct に残る。例えば長さの field を読んだ所で、上限を超えていれば、
  中身が届く前に断れる(中身の分の memory は要らない)。
- 失敗の後も `<format>_free()` を呼ぶ(下の「decode した vector の持ち主」)。次に試す時は、同じ byte 列の始めから
  もう一度 decode する。decode は入力を変えない。
- `value` は少なくともこれだけ要るという数で、届いても、その先でまた `SHORT_INPUT` になる事がある
  (例えば長さを読んでから、中身の分)。
- 大きさの決まった範囲(`sub_byte_length`)の中で入力が終わった時の扱いは、ADR 0074 の範囲の決まりによる。

## decode した vector の持ち主

decode が成功した後、struct の vector は次のどちらか:

| 中身 | どこを指すか | 誰の物 |
|---|---|---|
| byte の vector を写さずに読んだ物(`[n]u8`、`[..]u8` など) | 入力の buffer の中 | 入力の持ち主。入力の buffer より長くは使えない |
| `append` / `reserve` / `allocate` が作った物(要素が format の vector、`input.map` の結果など) | handler が確保した memory | 自分(handler) |

見分け方は `capacity`: **0 なら誰も確保していない**(入力や配列を指す view、または空)。0 でなければ handler が確保した物。

encode に渡す vector も同じ決まりで読まれる。自分の memory を指させて、encode に解放させたくない時は `capacity` を 0 にする
(`x :T(input = data)` の `data` は encode が作り直し、前の vector を free handler に渡す)。

vector を struct から取り出して自分で持つ時は、取り出した後で struct の側を空にしてから `<format>_free()` を呼ぶ
(`<format>_free()` は空の vector も free handler に渡すので、handler は `data == NULL` を飛ばす。上の `my_free` はそうしている):

<!-- c_example take_payload -->
```c
/* takes Payload out of a decoded frame and frees the rest. The result is ours (free it) if
   *owned is 1; else it is a view of the input: copy it if it must live longer than the input */
static uint8_t* take_payload(Frame* frame, FreeFunctionInput* free_input, size_t* size, int* owned) {
    VECTOR_OF(uint8_t) payload = frame->Payload;
    memset(&frame->Payload, 0, sizeof frame->Payload); /* Frame_free does not see it now */
    Frame_free(frame, free_input);
    *size = payload.size;
    *owned = payload.capacity != 0;
    return payload.data;
}
```

## struct の member と setter

生成された struct の member には、直接読み書きしてよい物と、getter / setter を通す物がある。

| member | 直接 | 例(`example/websocket.bgn` の `Frame`) |
|---|---|---|
| bit を詰めていない整数、enum、vector、配列、入れ子の format の field | 読み書きしてよい | `PayloadLength`、`Mask`、`Payload` |
| bit を詰めた field(1 byte に複数の field)。名前は `tmpNNN` | getter / setter だけ | `FIN`、`RSV1`、`Opcode`(`Frame_get_FIN` / `Frame_set_FIN` など) |
| 条件で有る無しが決まる field(union の中)。union の名前は `tmpNNN`、型は `UnionNN` | getter / setter を使う | `ExtendedPayloadLength`、`MaskingKey` |
| `case_of_<field>` | 読んでよい。直接 union に書く時だけ、一緒に書く | `case_of_ExtendedPayloadLength` |

- `tmpNNN` と `UnionNN` の数は `.bgn` が変わると変わる。program では名前を書かず、getter / setter を使う。
- union の setter は、その field を持つ条件を struct の今の値で決める。条件に使う field(例えば `PayloadLength`、`Mask`)を先に書く。
  条件に合わなければ setter は `false` を返し、何も変えない。
- setter の型は field の型の中で一番大きい物(`ExtendedPayloadLength` は `uint64_t`)。選ばれた arm の型に入らない値
  (`PayloadLength` が 126 の時の 70000)では setter は `false` を返し、何も変えない(arm も選ばない)。
- setter の `false` には失敗の種類 (`EbmError`) が無い。bit を詰めた field には setter しか書けないので、
  入らない値は setter で断られ、encode まで来ない。encode の `EBM_ERROR_VALUE` の「bit 数に収まらない」は、
  直接書ける member (`uint32_t` に持つ `u24` など) の値だけに出る。
- enum の field は member でない値も持つ(decode した値をそのまま encode する)。基底型が 32 bit より広い enum
  (`enum Flags: :u64`)は C の enum ではなく `typedef uint64_t Flags;`(`i64` なら `int64_t`)で、member は
  `#define Flags_read ((Flags)(0x1))` の macro(`case` に書ける)。`enum Flags` とは書けない。
  32 bit 以下の enum は C の enum のままで、その大きさが基底型の幅以上であることを `_Static_assert` で確かめる
  (C の enum の型は compiler が決める。`-fshort-enums` では合わないことがある)。

## 配列と format の写し (`a = b`)

`.bgn` の `a = b` は配列と format を写す。C の `=` は vector や pointer の memory を写さないので、生成された code は
後で変えられる値だけを自分で写す(どれを写すかは `rebrgen/src/ebmcodegen/stub/value_copy.hpp` が決める)。
変えられない値は写さず、今までと同じ code になる(`example/` の format には写しは無い)。

- 写しの memory は入力の handler が作る: decode の中では `DecoderInput` の `reserve`(vector)と `allocate`(自分を持つ format の node)、
  encode の中では `EncoderInput.reserve`(node は `sizeof(struct)` の要素 1 つ)。解放は同じ入力の `free_input` の
  `free` と `deallocate`。写しの vector は `capacity` が 0 でないので、struct に入った物は `<format>_free()` が解放する。
- encode で自分を持つ format を写す時は、`free_input->deallocate` が `reserve` の block も解放できる事。
  `deallocate` が NULL なら node を作らずに失敗する(文は `EncoderInput.free_input has no deallocate to free a node that a copy makes`)。
- decode の後で変えられる byte の vector(入力を指す view)は、読んだ所で写す。入力の buffer は変わらない。
- 写しや append をする `.bgn` の `fn`(呼ぶ先を通してでも)は、C では形が変わる:

| | 前 | 後 |
|---|---|---|
| 形 | `uint8_t LocalAppend_f(LocalAppend* self)` | `int LocalAppend_f(LocalAppend* self, DecoderInput* dinput, EncoderInput* einput, uint8_t* ebm_result)` |
| 結果 | 戻り値 | `*ebm_result` |
| 戻り値 | | 0: 成功、-1: 失敗(`.bgn` の検査。理由は呼んだ側が知らせる)、-2: 確保の失敗(関数が入力に `<Format>.<fn>: allocation failed` を知らせた) |

  decode の中から呼ぶ時は `DecoderInput` を、encode の中からは `EncoderInput` を渡し、他方は NULL にする(宣言の前の comment にも書いてある)。
  両方渡すと `dinput` を使う。使う方の handler(`reserve`、decode の append は `append`)が NULL なら、何も確保せずに失敗する
  (両方 NULL なら知らせる先も無い)。写しも append もしない `fn` の形は変わらない。
- `<format>_free()` は写しをする `fn` を呼ばない(`a == f()` の検査は飛ばす)。
- 写しを持つ変数と field は、別の値を代入される時に前の値を解放する。そこで C では、解放される値を共有する物も写しになり、
  写しを持つ変数への代入は(宣言も、どの分岐の代入も)写しになる。2 つが 1 つの memory を解放する事は無い。
- vector を持つ format を丸ごと代入すると、中の vector も写す(`ebm_copy_<Format>`)。vector が後で変わる時と、
  memory を持つ時(写し、append、decode の中の `input.map()`、decode の中で読んだ後に変える field)がそうである。
  写さない(C の struct の代入になる)のは、どちらも入力を指す view で何も変わらない時だけで、違いは見えない。
- 写しや append をする `fn` の呼び出しは、その式の文の前で行う。`&&`、`||`、`? :` の評価されない側と、前の条件が成り立った
  `elif` の条件では呼ばない(`if` の中で呼ぶ)。loop の条件で呼ぶと生成時の error になる(loop の中で変数に取って `break` する)。
- format の変数(`x := d` の後で `x` を変える)が写しを持つ encode と decode は、その変数を `struct <関数名>_owned` に持つ。
  `<関数名>` はそれを作って本体 `static int <関数名>_owning(...)` を呼び、失敗しても(入力が途中で終わっても)写しを解放する。
  呼ぶ側から見た形は変わらない。

## encode の例

`example/websocket.bgn` の `Frame` で、長さ 300 の mask した binary の frame を書く。長さは 3 つの形のどれかを自分で選ぶ。
`PayloadLength` が 126 なら 16 bit の、127 なら 64 bit の `ExtendedPayloadLength` が続く:

<!-- c_example write_frame -->
```c
/* writes a masked binary frame of len bytes into out[0..cap): its size, or 0 (w->text says why) */
static size_t write_frame(ConnWriter* w, const uint8_t* payload, size_t len, uint8_t* out, size_t cap) {
    Frame f;
    memset(&f, 0, sizeof f);
    Frame_set_FIN(&f, 1);
    Frame_set_Opcode(&f, OpCode_BinaryFrame);
    f.PayloadLength = len < 126 ? (uint8_t)len : len <= 0xFFFF ? 126 : 127; /* first: the setter looks at it */
    if (len >= 126) {
        Frame_set_ExtendedPayloadLength(&f, len);
    }
    f.Mask = 1; /* first: the setter of MaskingKey looks at it */
    ARRAY_OF(uint8_t, 4) key = {1, 2, 3, 4};
    Frame_set_MaskingKey(&f, key);
    f.Payload.data = (uint8_t*)payload; /* as it is: the encode masks it, and does not change it */
    f.Payload.size = len;
    memset(w, 0, sizeof *w);
    w->out.data = out;
    w->out.data_end = out + cap;
    if (Frame_encode(&f, &w->out) != 0) {
        return 0;
    }
    return w->out.offset; /* 308 for 300 bytes */
}
```

順番や長さを間違えた時の文(`kind` はどれも `EBM_ERROR_VALUE`):

| 間違い | setter | `Frame_encode` の文 |
|---|---|---|
| `PayloadLength` の前に `Frame_set_ExtendedPayloadLength` | `false` | `Frame.ExtendedPayloadLength: the condition chooses the case Frame_CASE_PayloadLength_126, but case_of_ExtendedPayloadLength names another case` |
| `Mask = 1` の前に `Frame_set_MaskingKey` | `false` | `Frame.MaskingKey: the condition chooses the case Frame_CASE_Mask_1, but case_of_MaskingKey names another case` |
| `PayloadLength` と `Payload.size` が違う | - | `Frame.Payload: the number of elements does not match its length`(`value` は `Payload.size`) |
| 70000 に 126 を選んだ | `false`(16 bit に入らない) | 1 行目と同じ(setter が何も書かないので) |

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`StateGetterItem_get_value(self, state)` は `StateGetterItem_get_value(self)`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
- `--omit-union-tag` (`config.c.omit_union_tag`) でも、state で枝が決まる union の `case_of_*` は残る。ゲッターはそれを見る。
