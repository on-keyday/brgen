---
title: "PHP の出力を使う"
weight: 14
---

# PHP の出力 (ebm2php) を使う

`ebm2php` が書く PHP の code の、失敗の扱いをまとめる (ADR 0074)。PHP 8.2 で確かめている。
外の package は要らない。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2php -i frame.ebm -o Frame.php --namespace App\\Proto
```

どの file にも runtime (`BgnError`, `BgnReader`, `BgnWriter`, `Bgn`) があり、同じ namespace で最初に読まれた
file の物が使われる。format は class になり、`decode()` と `encode()` を持つ。

```php
$m = Message::decode($bytes, 0, $next);   // $next: 読み終えた位置
$second = Message::decode($bytes, $next); // 続きから
$out = $m->encode();
```

## エラー

生成した code が投げる失敗は `BgnError` (`\RuntimeException` の subclass、生成した file の namespace にある) で、
次の method を持つ。`catch (\RuntimeException $e)` はそのまま使える。
利用者の `.bgn` の fn の中で投げられた、`BgnError` でない例外は、型を変えずにそのまま出る。

| method | 意味 |
|---|---|
| `kind()` | 失敗の種類 (下の表の定数。中身は `'short_input'` などの文字列) |
| `getCode()` | `kind()` と同じ物の整数 (unspecified 0、short_input 1、invalid 2、value 3、short_output 4、unsupported 5) |
| `getMessage()` | `"Message.body: input ends: 5 bytes needed, 1 left (at offset 3)"` のような文。人が読む物で、版で変わりうる |
| `path()` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `offset()` | 失敗した読みが始まる位置 (入力の文字列の先頭からの byte 数。`decode()` に offset を渡しても文字列の先頭から。範囲の中でも、`input = data` の中でも)。値の検査の失敗では、その前の最後の読みの始まり。分からない時と encode では `-1` |
| `needed()` | `SHORT_INPUT` の時、少なくともあと何 byte 要るか。分からない時は `0` |

program で分けるのは `kind()` でする。

| `kind()` | 意味 |
|---|---|
| `BgnError::SHORT_INPUT` | 入力が終わった。続きが届けば decode できるかもしれない |
| `BgnError::INVALID` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `BgnError::VALUE` | encode できない値 (検査に合わない、bit に入らない、union が条件と別の case を持つ) |
| `BgnError::SHORT_OUTPUT` | 書く先が足りない。PHP では出ない (`BgnWriter` は伸びる。他の言語と揃えるための名前) |
| `BgnError::UNSUPPORTED` | 生成した code ができない事 |
| `BgnError::UNSPECIFIED` | 分からない (`new BgnError('...')` で作った物、runtime の helper の失敗) |

```php
try {
    $m = Message::decode($buffer);
} catch (BgnError $e) {
    if ($e->kind() === BgnError::SHORT_INPUT) {
        // 続きを待つ。needed() byte より少なく足しても、その field は越えられない
    } else {
        echo "bad message: {$e->kind()} at {$e->offset()}: {$e->getMessage()}\n";
    }
}
```

次の物は `BgnError` ではなく、今まで通りの例外である。他の言語の panic や IndexError に当たる:
添字の外れ (`\OutOfRangeException`)、writer の byte 数に入らない値 (`\RangeException`)、
`decode()` に渡した offset が文字列の外 (`\InvalidArgumentException`)、0 での割り算 (`\DivisionByZeroError`)。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`$v->value($state)` は `$v->value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
