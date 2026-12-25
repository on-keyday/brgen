# encode が書く整数の範囲検査は LENGTH_CHECK の 1 種類として持つ

## 日付

2026-12-25

## 判断

encode が field の整数 (と enum) を書く前に「値がその field の幅に収まるか」を検査する。
この検査は新しい StatementKind にせず、`LengthCheckType::ENCODE_INT_RANGE` として
`LENGTH_CHECK` に載せる。範囲は field の型から分かるので `expected_length` は Nil にする。
各言語が答えるのは「その言語がこの型をどう持つか」の 1 つの knob だけとし、その答えで検査を省く。

## 動機

- **write once generate any language code**。Python や Java で u8 の field に 300 や -1 を入れると、
  encode は下位の bit だけを書き、失敗を返さない。setter を持つ言語 (c / go / rust / llvm の bit field) は
  範囲外を拒むので、言語によって結果が違っていた。検査を ebmgen で 1 回作れば、全言語で同じになる。
- 別の StatementKind にしない理由: 下ろし方 (lowered statement の `if → ERROR_REPORT`) も、
  言語側の扱い (既定は lowered を出し、言語が要らないと分かる時だけ省く) も、既存の長さ検査と同じだから。
  新しい種類にすると、全 backend の visitor に同じ分岐をもう 1 つ置くことになる。

## 具体例

```
format T:
    a :u24
    b :i4
    c :u8
```

`a` は C では `uint32_t` で持つので上限 (`a > 0xffffff`) だけを検査する。Java では `int` で持つので
上限と下限 (`a < 0`) の両方を検査する。`c` は C では `uint8_t` がちょうど表すので検査を出さない。
Python では型が無いので、`a`、`b`、`c` のどれにも検査を出す。

knob の答えは 3 つ:

| 答え | 出す検査 |
| --- | --- |
| ちょうど表す | 出さない |
| unsigned の広い型で持つ | 上限だけ (下限は常に偽なので、出すと警告になる) |
| それ以外 (既定) | 上限と下限 |

「ちょうど表す」と答えてよいのは、型が範囲の外の値を持てないときだけである。「書き込みの関数が検査する」は
理由にならない。config.type の format や bit group の中の format では、field を他の field と 1 つの整数に
詰めて書くため、field の値は mask されてから書かれる。このとき書き込みの関数が見るのは詰めた整数だけである。
Lua と PHP はこの理由で「ちょうど」と答えていたので、詰めて書く field の範囲の外の値が黙って切られていた。
今はどちらも「それ以外」と答える。そのため、1 つで書く field では書き込みの検査と二重になる。
ただし 64 bit の field は「ちょうど」と答える。どちらの整数も 64 bit なので、i64 の値はすべて持てる。u64 は bit の並びのまま持つ (2^63 以上は負の値になる)。
そのため範囲の外の値は無い。また、範囲の両端を literal で書くこともできない。u64 の上限は -1 になり、`> -1` は 0 以上のすべての値を落とす。
PHP では、2^63 の literal に付けた `-` の結果が float になる。詰めて書く 64 bit の field も同じで、値が整数に入っていれば mask で何も切れない。
その代わり、書き込みの検査だけだった時に比べた encode の時間 (7 回の中央値) は、BGP UPDATE で Lua 1.09 倍、PHP 1.13 倍、
50 個の LSA header の OSPFv3 database description で Lua 1.07 倍、PHP 1.12 倍になった。
検査を外す道 (下記) は残る。
PHP で検査を 1 回の比較にする形 (値を 1 度読み、`if ($v < low || $v > high)`) も試したが、CPU 時間 15 回の中央値で BGP 1.106 倍、OSPFv3 1.112 倍 (if 2 つの今の形は 1.118 倍と 1.105 倍) と差が無く、入れていない。

検査を出すかどうかは knob が決め、どう書くかは言語が別の hook (`int_range_check_custom`) で変えてよい。
Python は `if not (0 <= v <= max)` と書き、値を 1 回だけ読む (if 2 つの形より encode が速い)。

byte 境界で始まりも終わりもしない bit group の中の format は group が中の field を直接まとめて書く
(transform/bit_fields.cpp) ので、中の format の encode にある ENCODE_INT_RANGE (これだけ。ほかの LENGTH_CHECK を持つ
format は今までどおり group に入れない) を group の側で `outer.inner.x` に付け替えて作り直し、1 bit も書かないうちに全部を検査する。

検査は既定で入れ、速さのために外せる (意味を揃える処理は既定で入れ、外すのは使う人が選ぶ)。読む順は
`.bgn` の `config.<lang>.no_encode_range_check` → ジェネレーターの `--no-encode-range-check` → 既定 (検査あり) で、
共有の knob (`ebmcodegen::util::no_encode_range_check`) を既定の Statement_LENGTH_CHECK が 1 か所で読むので、全言語で効く。
外すと、幅に入らない値は上位の bit が消えて書かれるか (Java、Scala、C#、Ruby、TypeScript、C++ など)、言語の側の error になる
(Python の 1 byte の field の `ValueError`、Lua と PHP の値を書く関数が拒む `8 does not fit in u3` など)。ビットフィールドは encode の mask が残るか、値が書かれずに失敗するので、隣の bit は壊れない。
外せるのは ENCODE_INT_RANGE だけで、ENCODE_VECTOR_LENGTH などの長さ、配列の境界、setter の検査は外せない。
検査なしに比べた encode の時間 (7 回の中央値) は、Python で BGP UPDATE 1.32 倍、50 個の LSA header の OSPFv3 database description 1.23 倍、Java で 1.09 倍と 0.97 倍 (Java は誤差の内)。

## これは X を意味しない

- **mask をやめる、という意味ではない。** 検査を省いた言語でも、encode の mask はそのまま残す。
- **enum の未知の値を拒む、という意味ではない。** enum は基底の型の幅だけを見る。幅に収まる未知の値は今までどおり書く。
- **float と bool は対象外。**
- **要らない検査が 1 つも出ない、という意味ではない。** Go と Rust の畳んだ union の arm (QUIC VarInt の値など) は
  setter が範囲を守るので検査は要らないが、knob は field そのものが bit group にあるかしか見ないので出る。結果は正しい。
- **decode した値への検査を省く、という意味ではない。** encode はその値がどこから来たかを知らないので、
  decode で得た値にも検査がかかる。

## 代替案（あれば）

- **新しい StatementKind `INT_RANGE_CHECK`**: 却下。上の通り、扱いが `LENGTH_CHECK` と同じになる。
- **言語ごとに encode の hook で検査を書く**: 却下。同じ判断を backend の数だけ書くことになり、書き忘れた言語は
  黙って下位の bit を書く。
- **knob を bool にして、下限は常に出す**: 却下。unsigned で持つ言語 (rust、C#、clang) で、常に偽になる比較の警告が出る。
