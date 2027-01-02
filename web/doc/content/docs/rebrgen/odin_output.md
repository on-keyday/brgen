---
title: "Odin の出力を使う"
weight: 14
---

# Odin の出力 (ebm2odin) を使う

`ebm2odin` が書く Odin の code を、利用者の program から使うための約束をまとめる (設計は ADR 0084)。
Odin dev-2026-12 (linux amd64) で確かめている。他の版と他の OS では確かめていない。使う package は `base` と `core` だけ。

## 生成

```sh
mkdir frame
ebmgen -i frame.bgn -o frame.ebm
ebm2odin --package-name frame -i frame.ebm -o frame/frame.odin
odin build . -out:main      # main.odin が `import "./frame"` する
```

1 つの .bgn が 1 つの `.odin` になる。**1 つの file を 1 つの directory (package) に置く**。失敗の型 `Error` などの runtime が file の中に入っているので、
2 つを同じ package に置くと名前が重なって compile できない。package の名前は `--package-name` で決める (既定は `generated`)。

format は `struct` になる (`format Message` → `Message`)。名前は次のように変わる。

- 型、field、enum の member は .bgn のまま。予約語 (`map` `in` `context` `proc` など) は後ろに `_` が付く。
- 型と関数は 1 つの scope にあるので、生成した名前 (`decode_Message` `destroy` `Error` など) と重なる時は、生成の時に 2 つの名前を挙げた error になる
  (番号を付けて逃げない、ADR 0044)。
- `bgn` `Bgn` で始まる型と関数は内側の物で、変わりうる。

## decode と encode

例の format:

<!-- odin_bgn begin -->
```
input.endian = config.endian.big

enum Kind:
    :u8
    text = 1
    number = 2

format Message:
    kind :Kind
    length :u16
    body :[length]u8
    kind != Kind.number || length == 4
```
<!-- odin_bgn end -->

| 関数 | 返す物 |
|---|---|
| `decode_Message(data, allocator)` | `(v: Message, size: int, err: Error)`。`size` は読んだ byte 数 |
| `encode_Message(&v, allocator)` | `(out: []u8, err: Error)`。使い終わったら `delete(out, allocator)` |
| `encode_into_Message(&v, buf)` | `(size: int, err: Error)`。`buf` の先頭に書く。足りなければ `.Short_Output` |
| `append_Message(&out, &v)` | `err: Error`。`[dynamic]u8` の後ろに書く。失敗したら `out` の長さは元のまま |
| `destroy_Message(&v, allocator)` | 値の持つ memory を返し、値を全部 0 にする |
| `clone_Message(v, allocator)` | `(r: Message, err: Error)`。深い写し |

`allocator` は省くと `context.allocator`。`encode`、`destroy`、`clone` は、型で選ぶ名前 (`destroy(&v)`) でも呼べる。

- decode は `data` の先頭から 1 つ読む。**余りは誤りにしない**。全部読み切ったかは `size == len(data)` で見る。次の値は `data[size:]` にある。
- decode は入力を写して読み、返した値は入力と memory を共有しない (入力の buffer を後で書き換えても、値は変わらない)。
- decode が失敗した時は、消す物は残らない (`v` は全部 0、`size` は 0)。
- 配列の長さの field (`length`) は、encode が入れ直さない。合わない時は `.Value` の失敗になる。setter (`Message_set_body(&v, body)`) は長さも入れ、入らなければ `false` を返す。
- encode は `^Message` を取る。値を変えるのは、.bgn が encode の中で field を入れる形 (`input = data` など) の時だけ。

値の形:

| .bgn | Odin |
|---|---|
| 符号無し整数 | 入る幅の `u8` `u16` `u32` `u64` (u24 は `u32`)。encode の時に幅に入るかを調べる |
| 符号付き整数 | `i8` `i16` `i32` `i64` |
| 浮動小数点 | f16 と f64 は `f64`、f32 は `f32` |
| 固定長の配列 `[4]u8` | `[4]u8` (値として struct の中に入る。64 KiB を超える物は、生成の時に warning が出る。stack を超えうるため) |
| 長さの変わる配列 | `[dynamic]T` |
| enum | `enum u8`。名前の無い値も持てる (`Kind(7)`) |
| 条件の中の field | struct には、どの条件の組かを持つ union の field が 1 つ入る (名前は生成の都合の物)。読むのは getter (`Opt_a(&v)` → `(Maybe(u16), Error)`)、入れるのは setter (`Opt_set_a(&v, x)` → `(bool, Error)`)。条件を決める field を先に入れる |
| 自分を含む format | `^T` (無い事は `nil`。getter も `Maybe` でなく `^T` を返す) |

getter、setter、.bgn の `fn` は `Message_名前(&v, ...)` になる。**失敗しえない物は `Error` を返さない**
(例えば、memory を持たない field の getter は `Maybe(T)` だけの事がある)。

## エラー

`Error` は `union { Failure, runtime.Allocator_Error }` で、`nil` が成功。最後の戻り値なので `or_return` がそのまま使える。
中身は `if f, ok := err.(frame.Failure); ok { ... }` で取り出す。

`Failure` の field:

| field | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表) |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。format や fn の名前だけの事も、空の事もある |
| `what` | 何が起きたか。人が読む物で、版で変わりうる |
| `offset` | 失敗した読みが始まる位置 (入力の先頭からの byte 数)。値の検査の失敗と encode では `-1` |
| `needed` | `.Short_Input` の時、あと何 byte 要るか。分からない時は `0`。足りても、次の field でまた足りなくなる事はある |

`path` と `what` は定数の文字列なので、失敗の時に確保しない。`error_text(err)` は `"Message.body: ..."` の 1 つの文を作る (`delete` する)。

program で分けるのは `kind` (`Error_Kind`) でする (ADR 0074)。

| `kind` | 意味 |
|---|---|
| `.Short_Input` | 入力が終わった。続きが届けば decode できるかもしれない |
| `.Invalid` | 入力が誤り。続きを足しても直らない。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `.Value` | encode できない値 |
| `.Short_Output` | 書く先が足りない (`encode_into_X`) |
| `.Unsupported` | 生成した code ができない事 |

memory の確保の失敗は `Failure` でなく、`runtime.Allocator_Error` の腕で返る。

生成した code は、添字、長さ、0 割り、union の腕を先に調べて `Error` を返す。Odin の境界の検査には頼らないので、`-o:speed -no-bounds-check` でも同じ結果になる
(unictest は既定と `-o:speed -no-bounds-check` の両方で、memory の残りと二重の解放も見ながら動かしている)。

## memory

- 値は、中の `[dynamic]T` と `^T` を全部持つ。`destroy` は 1 回だけ呼ぶ。
- `=` は `[dynamic]T` と `^T` を共有する。`b := a` の後に両方を `destroy` すると二重の解放になる。別にしたい時は `clone`。
- getter が返す値は、元の値の中を見ているだけ。`destroy` しない。元の値を変えるか消した後は使わない。
- setter は渡した値を写す。渡した物は呼んだ側が持ったまま。
- field を直に入れる時は持ち主が移る: `append(&v.body, ..data)` で足すか、自分で作った `[dynamic]T` を入れる。`v.body[:]` は `[]T` として読める。
- setter と、値を変える encode は、新しい中身を `context.allocator` (encode_X は引数の `allocator`) で作る。**値を変える encode に、値より先に消える allocator
  (`context.temp_allocator` など) を渡さない**。
- decode に arena の allocator を渡した時は、`destroy` の代わりに arena を消せばよい。

## 続きを待つ (TCP の stream)

`.Short_Input` の時は、byte を捨てずに取っておき、届いた分を後ろに足して、もう一度 decode する。
この節の code は試験 `rebrgen/test/odin_doc/run.py` で動かしている。

<!-- odin_example begin -->
```odin
package reader

import "../frame"

MAX_SIZE :: 1024 * 1024

Reader :: struct {
	kept: [dynamic]u8, // the bytes that are kept
	size: int,         // how many of them the next decode needs
}

Feed_Error :: union {
	frame.Error,
	Too_Long,
}

Too_Long :: struct {}

// Adds the messages that are complete to out; the rest is kept for the next call
feed :: proc(r: ^Reader, data: []u8, out: ^[dynamic]frame.Message) -> Feed_Error {
	if _, err := append(&r.kept, ..data); err != nil {
		return frame.Error(err)
	}
	if len(r.kept) < r.size {
		return nil
	}
	pos := 0
	for {
		v, size, err := frame.decode_Message(r.kept[pos:])
		if err == nil {
			append(out, v)
			pos += size
			continue
		}
		failure, ok := err.(frame.Failure)
		if !ok || failure.kind != .Short_Input {
			return err
		}
		need := len(r.kept) - pos + max(failure.needed, 1)
		if need > MAX_SIZE {
			return Too_Long{}
		}
		remove_range(&r.kept, 0, pos)
		r.size = need
		return nil
	}
}
```
<!-- odin_example end -->

- 上限を自分で決める。長さの field が大きい値の時も `.Short_Input` なので、上限が無いと、来ない byte を待って memory が増える。
- 揃うまで decode を呼ばない (`size`)。届くたびに decode を呼ぶと、大きい field 1 つでも読み直しが続く。
- decode は毎回先頭から読み直す。**要素の多い配列は、届くたびに全部を読み直すので、時間が大きさの 2 乗になる**。その時は、個数の所までと要素とを別の format として decode し、読めた要素を自分で持つ。

## できない事

次の形は、生成の時に error で断る。

- byte の境界に揃わない書き込み (`ebmgen` の message に `not part of a byte aligned group` と出る)。byte に揃う bit field の組は使える。
- 上の「生成」の、重なる名前。

他に:

- 複数の .bgn を 1 つの package に置く形、失敗の型を共有する形はまだ無い。
- 入力を写さずに指す形はまだ無い。
- 入力は byte の列 1 つ。stream から少しずつ読む口は無い (上の `feed` の形にする)。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`Format_value(&v, &state)` は `Format_value(&v)`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
