---
title: "Dart の出力を使う"
weight: 15
---

# Dart の出力 (ebm2dart) を使う

`ebm2dart` が書く Dart の code の、失敗の扱いをまとめる (ADR 0074)。Dart 3.14 で確かめている。
Dart 3.3 以降で動き、64 bit の int が要る (Dart VM、native、dart2wasm。dart2js では `UnsupportedError`)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2dart -i frame.ebm -o frame.dart
# 2 つ目からは、BgnException と BgnErrorKind を 1 つ目から import する
ebm2dart -i other.ebm --runtime-import=frame.dart -o other.dart
```

format は class になり、`decode()` と `encode()` を持つ。Dart の名前は ASCII だけなので、.bgn の ASCII でない文字は
`u<16 進>` になる (`format データ:` は `class U30c7u30fcu30bf`、field `名前` は `u540du524d`。ADR 0044)。

```dart
final (m, next) = Message.decode(bytes);       // next: 読み終えた位置
final (second, _) = Message.decode(bytes, next); // 続きから
final out = m.encode();
```

入力も出力も `Uint8List` で、自前の reader や writer の型は公開しない。中で使う物は `_BgnReader` のように `_` で始まり、
その file (library) の外からは見えない (ADR 0079)。公開の名前は、format の型、`BgnException`、`BgnErrorKind` だけになる。

```dart
import 'frame.dart';
import 'other.dart';  // --runtime-import=frame.dart で作った

try {
  final (m, next) = Message.decode(bytes);
  final (o, _) = Other.decode(bytes, next);
} on BgnException catch (e) {  // どちらの decode の失敗もここに来る
  print('${e.kind.name} at ${e.offset}');
}
```

`--runtime-import` を付けずに作った file は、それぞれが自分の `BgnException` を持つ。両方を import して
`BgnException` を名指しすると名前がぶつかるので、並べて使う時は上のように共有する。`--no-runtime` は
import も書かない (自分で足す人のための物)。

## エラー

生成した code が投げる失敗は `BgnException` (`Exception` を implements する) で、次の物を持つ。
利用者の `.bgn` の fn の中で投げられた、`BgnException` でない error は、型を変えずにそのまま出る。

| member | 意味 |
|---|---|
| `kind` | 失敗の種類 (`BgnErrorKind`、下の表) |
| `message` | `"Message.body: input ends: 5 bytes needed, 1 left (at offset 3)"` のような文。人が読む物で、版で変わりうる。`toString()` は `'BgnException: ' + message` |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `offset` | 失敗した読みが始まる位置 (入力の先頭からの byte 数。`decode()` に offset を渡しても先頭から。範囲の中でも、`input = data` の中でも)。値の検査の失敗では、その前の最後の読みの始まり。分からない時と encode では `-1` |
| `needed` | `shortInput` の時、少なくともあと何 byte 要るか。分からない時は `0` |

program で分けるのは `kind` でする。

| `kind` | 意味 |
|---|---|
| `BgnErrorKind.shortInput` | 入力が終わった。続きが届けば decode できるかもしれない |
| `BgnErrorKind.invalid` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `BgnErrorKind.value` | encode できない値 (検査に合わない、bit に入らない、union が条件と別の case を持つ) |
| `BgnErrorKind.shortOutput` | 書く先が足りない。Dart では出ない (出力は伸びる。他の言語と揃えるための名前) |
| `BgnErrorKind.unsupported` | 生成した code ができない事 |
| `BgnErrorKind.unspecified` | 分からない (`BgnException('...')` で作った物、添字の外れなど runtime の helper の失敗) |

```dart
try {
  final (m, _) = Message.decode(buffer);
  handle(m);
} on BgnException catch (e) {
  if (e.kind == BgnErrorKind.shortInput) {
    // 続きを待つ。e.needed byte より少なく足しても、その field は越えられない
  } else {
    print('bad message: ${e.kind.name} at ${e.offset}: ${e.message}');
  }
}
```

今までの `on BgnException catch (e)` と `e.message`、`BgnException('...')` はそのまま使える。

Dart の名前は ASCII だけなので、ASCII でない名前を持つ `.bgn` (`format サンタ:` など) は、今はまだ Dart にできない。

## 利用者が直す事 (ADR 0079 より前の生成物から)

- `BgnReader`、`BgnWriter`、`Bgn` は無くなった。`decode(Uint8List, [offset])` と `encode()` を使う。次の位置は `decode` の 2 つ目の値、
  失敗の位置は `BgnException.offset`。
- `BgnException` の `of()`、`missing()`、`placedIn()`、`inRange()`、`inWholeInput()`、`inEncode()` は無くなった。自分で作る時は
  `BgnException('...', kind: BgnErrorKind.invalid, path: 'Message.body', offset: 3)`。`BgnException('...')` は今までと同じ。
- `--no-runtime` で作った file に 1 つ目の import を手で足していたら、`--runtime-import` に替えられる。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v.value(state)` は、引数の無い getter の `v.value`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
