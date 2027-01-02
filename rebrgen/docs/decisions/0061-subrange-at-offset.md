# offset 付きの subrange は入力全体の先頭から読む

## 日付

2026-12-27

## 判断

`input = input.subrange(n, off)` の decode は、入力全体の `off` byte 目から `n` byte を読み、
読んだ後の位置を元に戻す。次の field は、offset の無い所の続きから読む。

- 入力全体の先頭は、利用者が呼んだ decode が始まった位置。`input.offset` の 0 と同じ (ADR 0038/0039)。
- 入れ子の subrange の中でも、`off` は入力全体の先頭から数える。親の範囲の外でも、入力全体の中なら読める。
  `input = data` の中では、data が入力全体になる (2027-01-02、ADR 0088)。
- `n` や `off` が負、`off + n` が桁あふれする、`off + n` が入力の終わりを超える、は decode の失敗。
  `n` が 0 でも、`off` が入力の外なら失敗。長さ 0 の時に `off` を見ない形式は、.bgn で `if` を書く。
- 読み残しは ADR 0060 と同じ失敗。長さが `..` なら入力全体の終わりまでが範囲で、読み残しは見ない。
- 範囲の中の `input.offset` と `input.align` は `off` から数える。読んだ後は元の値に戻る。
- encode は、書く形が決まるまで必ず失敗する。

## 動機

- ELF の section や NTLM の payload は、header が「先頭から何 byte 目」と書く。これが読めないと形式を表せない。
- これまでは生成された code が黙って違う所を読んだ。`off` から読むのは c だけで、その c も数え始めは
  入力全体ではなく、いま居る範囲の先頭だった。入れ子では違う所を読む。

## 実装

入れ子の decode からも入力全体に届く必要がある。ADR 0039 の RuntimeState に、入力全体を指す member
`whole_input` を足す。要る decode だけに渡り、入口の decode の形は変わらない。EBM の構造も変えない。

- `propagate_io_input_desc` と `lower_runtime_state` の gate に「offset 付きの subrange がある」を足す。
- 入口の wrapper が `whole_input` を、呼ばれた時の位置から後ろの入力で初期化する。
- `SUB_BYTE_RANGE` (`seek_bytes`) の hook は、`runtime_state.whole_input` の `off` から子の入力を作り、
  `runtime_state.offset` を `off` にして中を読み、元の値に戻す。親の入力は動かさない。

| 入力の形 | 言語 | `off` の読み方 |
|---|---|---|
| 全体が memory にある | go (slice-io, append-io, bit-stream)、rust (zero-copy, async-zero-copy の slice の decode)、c、ts、java、csharp、scala、kotlin、dart、swift、php、lua、hike、llvm、rmw | 全体から切り出す |
| 作り方による | cpp (`futils::binary::reader`) | memory の上の reader は全体から切り出す。`ReadStreamHandler` 付きの reader は、読んだ所を捨てる事があるので、理由を書いた実行時の失敗 |
| seek できるかは object による | python (`BinaryIO`)、ruby (`IO`) | seek できれば動かして戻す。できなければ「覚える入力」 |
| 前にしか進めない | go (std-io)、rust (std-io, async)、zig (`anytype` の reader。seek できる reader も同じに扱う) | 「覚える入力」 |
| 未対応 | wuffs、p4、z3 | 生成 error |

対応していない生成器は生成 error で止まる (`check_no_subrange_at_offset`)。対応した生成器が
`config.subrange_offset_is_followed` を立てる。

「覚える入力」は、入口の wrapper が元の stream を包む物。読んだ byte をすべて覚え、`off + n` が
まだ読んでいない所なら、そこまで先に読んで覚える。普通の読みは覚えた所から順に出す。

- 読む場所は memory の言語と同じになる。違う所を黙って読む事は無い。
- 先に読むのは `off + n` まで。stream の終わりまで読む事はしない (長さが `..` の時を除く)。
- decode が終わった時、元の stream は「最後の field の後」より先に進んでいる事がある。
  戻せないので、生成した code の comment に書く。offset 付きの subrange を使わない形式の生成物は変わらない。
- memory は読んだ分だけ使う。長さは入力から来るので、先に確保せず、少しずつ読んで足す。

## 具体例

- `example/elf.bgn`: program header、section header、section の中身。
- `example/net_app/ntlm.bgn`: CHALLENGE_MESSAGE の `target_name` と `target_info`。

## これは X を意味しない

- file の先頭ではない。file の途中で decode を呼べば、そこが 0。SMB や HTTP の中の NTLM は、
  NTLM の message の先頭から数えるので、この形でないと読めない。
- 範囲どうしの重なりは調べない。同じ所を 2 回読む形式も、隙間がある形式も読める。
- decode の外の fn (zip の `fn localHeader` のように、decode が済んだ object で呼ぶ物) は対象外。元の入力をもう持っていない。
- 再帰は読まない。offset 付きの subrange を通って自分自身に戻る形式は、同じ byte を何度でも読めて、作られた
  入力で終わらない再帰になるので、生成 error にする。要る形式が出た時に、深さの上限を設計する。
- 「入力を使い切ったか」の検査 (go の `DecodeExact`、rust の `decode_exact`) は変えない。数えるのは最後の field の
  後までで、offset で読んだ所は入らない。そのため、後ろに section を持つ ELF では失敗する。

## 代替案

- 子の入力の object に、親の入力を持たせる: 自前の class の言語では簡単だが、go の slice や
  `std::io::Read` には持たせる場所が無い。先頭も「object の先頭」になり、途中から呼んだ時に違う。
- 前にしか進めない入力では実行時の失敗にする: code は小さい。しかし header の後ろを指すのが普通なので、
  ほとんどの入力で失敗し、読めるとは言えない。
- 最初に stream の終わりまで読む: 簡単だが、終わらない stream (socket) で止まる。
