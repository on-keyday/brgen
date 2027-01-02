---
title: "TypeScript の出力を使う"
weight: 16
---

# TypeScript の出力 (ebm2ts) を使う

`ebm2ts` が書く TypeScript (と JavaScript) の code の、失敗の扱いをまとめる (ADR 0074)。Node.js 22 で確かめている。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2ts -i frame.ebm -o frame.ts
ebm2ts -i frame.ebm --javascript -o frame.js   # 型の無い JavaScript
ebm2ts -i frame.ebm --use-bigint -o frame.ts   # 64 bit の整数を bigint で持つ
ebm2ts -i frame.ebm --trace -o frame.ts        # 読んだ項目の位置を、渡した object に知らせる (exec_model の `--trace`)
```

format は interface と、`<Format>_decode(io)` と `<Format>_encode(io, value)` になる。`io` は `{ view: DataView, offset: number }` で、読み書きすると `offset` が進む。

```ts
const m = Message_decode({ view: new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength), offset: 0 });
const out = { view: new DataView(new ArrayBuffer(1024)), offset: 0 };
Message_encode(out, m);
const written = new Uint8Array(out.view.buffer, 0, out.offset);
```

## エラー

生成した code が投げる失敗は `BgnError` (`Error` を extends する) で、次の物を持つ。
利用者の `.bgn` の fn の中で投げられた、`BgnError` でない error は、型を変えずにそのまま出る。

| member | 意味 |
|---|---|
| `name` | いつも `"BgnError"` |
| `kind` | 失敗の種類 (`BgnErrorKind`、下の表)。文字列 |
| `message` | `"Message.body: input ends: 5 bytes needed, 1 left (at offset 3)"` のような文。人が読む物で、版で変わりうる |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `what` | `message` から `path` と offset を除いた物 |
| `offset` | 失敗した読みが始まる位置 (`io.view` の先頭からの byte 数。`io.offset` が 0 でなくても view の先頭から。範囲の中でも、`input = data` の中でも)。値の検査の失敗では、その前の最後の読みの始まり。分からない時と encode では `-1` |
| `needed` | `short_input` と `short_output` の時、少なくともあと何 byte 要るか。分からない時は `0` |

program で分けるのは `kind` でする。

他の言語と違う所:

- 値の検査の失敗の `offset` は、その生成した file の中での最後の読みの始まり。別の `.bgn` から作った file の decode を呼んだ後の検査では、その file の読みは数えない。
- 長さの決まった書く範囲 (`output.subrange(n)`) に n byte より多く書くと、`kind` は `value` で、文は入りきらなかった書き込みの物 (`"Pair.r: output ends: 2 bytes needed, 1 left"`)。`subrange length mismatch` は少なかった時だけ。
- 配列の要素の数が長さの field と合わない encode の文は `"PureLabel.data: 2 elements, but the length is 3"` (Java と同じ)。

| `kind` | 意味 |
|---|---|
| `BgnErrorKind.SHORT_INPUT` (`"short_input"`) | 入力が終わった。続きが届けば decode できるかもしれない |
| `BgnErrorKind.INVALID` (`"invalid"`) | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `BgnErrorKind.VALUE` (`"value"`) | encode できない値 (検査に合わない、bit に入らない、union が条件と別の case を持つ、長さの決まった範囲に入らない) |
| `BgnErrorKind.SHORT_OUTPUT` (`"short_output"`) | 書く先 (`io.view`) が足りない。`needed` byte より大きい view で書き直せば進める |
| `BgnErrorKind.UNSUPPORTED` (`"unsupported"`) | 生成した code ができない事 (`--use-bigint` 無しで 2^53 を越える整数など) |
| `BgnErrorKind.UNSPECIFIED` (`"unspecified"`) | 分からない |

**今までとの違い**: 前は入力の終わりで `DataView` の `RangeError` か `Error("unexpected EOF: ...")` が出ていた。
今は入力の終わりも `BgnError` で、`RangeError` は出さない。入力の終わりを `RangeError` で見分けていた program は、
`kind` を見るように直す必要がある。encode で書く先が足りない時も、`RangeError` でなく `short_output` になった。

`BgnError` と `BgnErrorKind` は生成した file ごとに 1 つある。`instanceof BgnError` が真になるのはその file の
class の error だけで、別の `.bgn` から作った file が投げた error には偽になる。どの file の error でも同じに扱うには、
名前で見る。

```ts
try {
    handle(Message_decode(io));
} catch (e) {
    if (e instanceof Error && e.name === "BgnError") {
        const err = e as BgnError;
        if (err.kind === BgnErrorKind.SHORT_INPUT) {
            // 続きを待つ。err.needed byte より少なく足しても、その field は越えられない
        } else {
            console.log(`bad message: ${err.kind} at ${err.offset}: ${err.message}`);
        }
    } else {
        throw e;
    }
}
```

`bgnMissing()`、`bgnPlacedIn()`、`bgnInRange()`、`bgnInWholeInput()`、`bgnInBytes()`、`bgnOverRange()`、
`bgnInEncode()` と、`_` で始まる field は、生成した code のための物で、別の file の生成した code から呼べるように public にしてある。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`Format_get_value(v, state)` は `Format_get_value(v)`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
- state で枝が決まる union を持つ struct には `case_of_<union>?: number` が足される。decode とセッターが書き (k 番目の枝は k)、ゲッターが見る。
  利用者は書かない。union の値はセッターで入れる。
