---
title: "SystemVerilog の出力を使う"
weight: 22
---

# SystemVerilog の出力 (ebm2systemverilog) を使う

`ebm2systemverilog` が書く SystemVerilog の code を、testbench (検証用の program) から使うための約束をまとめる (設計は ADR 0086)。
検証用の形で、class、queue、string を使う。合成 (回路にする事) はできない。
Verilator 5.054 (`verilator --binary`) で確かめている。`--binary` は Verilator 5.002 以降にある。Icarus Verilog は unpacked struct と `ref` 引数を通せないので使えない。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2systemverilog -i frame.ebm --package-name=frame > frame.sv
verilator --binary -Wno-WIDTH -Wno-UNSIGNED -Wno-CMPCONST --top-module main frame.sv main.sv
```

1 つの .bgn が 1 つの `package` になる。名前は `--package-name=NAME`、無い時は .bgn の名前。import する .bgn も同じ package に入る。
失敗の型 `BgnError`、入力と出力の `BgnReader` / `BgnWriter` などの runtime も package の中にある。
利用者は `frame::Message` と書くか、`import frame::*;` する。

Verilator の warning のうち、上の 3 つ (幅、符号無しの比較、定数の比較) は生成した code に出るので外す。

名前は次のように変わる。

- SystemVerilog の keyword (`type`、`end` など) と、`bgn_` `Bgn` で始まる名前は、後ろに `_` が付く。
- getter と setter は `get_<name>` と `set_<name>` (SV の class は field と function が 1 つの名前空間)。.bgn の名前で `get_` か `set_` で始まる物にも `_` が付く。
- enum の member は `Kind_text` (型の名前と `_` と member の名前)。
- ASCII でない文字は `u<16 進>` になる (ADR 0044 の既定。Verilator は ASCII の名前だけを取る)。
- `bgn_` `Bgn` で始まる型と関数は runtime の物 (中の物) で、変わりうる。使うのは下の表の物だけにする。

## decode と encode

例の format:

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
    if kind == Kind.text:
        second :u8
```

| 関数 | 返す物 |
|---|---|
| `m = new;` | 既定の値の object |
| `e = m.decode(r)` | `BgnError` の handle。成功は `null`。`r` は `BgnReader` で、`r.data` (`byte unsigned [$]`) を `r.pos` から読み、`r.pos` を進める |
| `e = m.encode(w)` | `BgnError` の handle。成功は `null`。`w` は `BgnWriter` で、`w.data` の後ろに書く |
| `m.get_second()` | 条件の中の field の値。今の条件に無い時はその型の既定の値 (0、class なら `null`) |
| `m.set_second(x)` / `m.set_body(q)` | 入れられたら `1`。条件が合わない、長さの field に入らない時は `0` で、何も変えない |

```systemverilog
module main;
    initial begin
        automatic frame::Message m = new;
        automatic frame::BgnReader r = new;
        automatic frame::BgnWriter w = new;
        automatic frame::BgnError e;
        r.data = '{8'h01, 8'h00, 8'h02, 8'h41, 8'h42, 8'h07};
        e = m.decode(r);
        if (e != null) $display("decode: %s", e.msg);
        else $display("kind=%s length=%0d second=%0d next=%0d", m.kind.name(), m.length, m.get_second(), r.pos);
        if (m.set_body('{8'h43})) e = m.encode(w);   // length も 1 になる
        $display("%p", w.data);                       // '{'h1, 'h0, 'h1, 'h43, 'h7}
        $finish(0);
    end
endmodule
```

- decode は余りを誤りにしない。全部を使ったかは `r.pos == r.data.size()` で見る。
- 続けて読む時は、同じ `r` で次の decode を呼ぶ。
- encode が失敗した時、`w.data` に途中まで書いた byte が残る事がある。失敗した時は新しい `BgnWriter` で書き直す。
- 配列の長さの field (`length`) は、encode が入れ直さない。合わない時は `BGN_VALUE` の失敗。setter は長さも入れる。
- format は class なので、`=` は同じ object を指す (写さない)。深い写しの関数はまだ無い。写す時は encode して decode する。
- ebmgen に `--encode-without-checks` を付けると、検査をしない `encode_without_checks(w)` も生成する (誤った packet を作る試験に使う。ADR 0087)。

値の形:

| .bgn | SystemVerilog |
|---|---|
| 符号無し整数 | `bgn_u<n>` = `bit [n-1:0]` (u24 は 24 bit のまま)。2 値なので x と z は無い |
| 符号付き整数 | `bgn_i<n>` = `bit signed [n-1:0]` |
| 浮動小数点 | f32 も f64 も `real` (Verilator の `shortreal` は値を正しく持たない)。f32 は読み書きの時に binary32 との間で写す。計算の途中は f32 に丸めない。f16 はまだ無い (生成の誤り) |
| 固定長の配列 | unpacked の配列 `T x[N]` (代入で写る) |
| 可変長の配列 | queue `T x[$]` (代入で写る) |
| enum | `typedef enum` の型。名前の無い値も持てる (`Kind'(9)`。`name()` は空) |
| format | `class` (全部 `BgnAny` の子) |
| 条件ごとに型が違う field | `BgnAny` の handle。中の class は getter で取り出す。条件に合わない時は `null` |
| 自分を含む format | class の handle。無い事は `null` |

SV の整数には「無い」が無い。条件の外の field の getter は 0 を返すので、あるかどうかは条件の field (上の `kind`) で見る。

## エラー

`BgnError` は class で、次の field を持つ。SV に例外は無いので、生成した code は失敗を返り値で伝え、`$fatal` や `$error` は使わない (testbench を止めない)。

| field | 意味 |
|---|---|
| `kind` | 失敗の種類 (下の表)。`kind_name()` は `"short_input"` などの文字列 |
| `msg` | `"Message.body: input ends: 5 bytes needed, 0 left"` のような文。人が読む物で、版で変わりうる |
| `path` | 失敗した所の .bgn の名前。`"Message.body"`。空の事もある |
| `offset` | 失敗した読みが始まる位置。入力の先頭からの byte 数。値の検査の失敗と encode では `-1` |
| `needed` | `BGN_SHORT_INPUT` の時、あと何 byte 要るか。分からない時は `0` |

| `kind` | 意味 |
|---|---|
| `BGN_SHORT_INPUT` | 入力が終わった。続きを `r.data` に足して、`r.pos` を decode の前の値に戻して読み直せば、decode できるかもしれない |
| `BGN_INVALID` | 入力が誤り。長さの決まった範囲 (`input.subrange(n)`) の中で足りない時もこれ |
| `BGN_VALUE` | encode できない値 |
| `BGN_SHORT_OUTPUT` | 書く先が足りない。SV では出ない (queue は伸びる) |
| `BGN_UNSUPPORTED` | 生成した code ができない事 |

制限: .bgn の fn の中の 0 割り、範囲の外の添字、幅以上の shift は、先に調べない。SystemVerilog では結果が x (範囲の外の読みは既定の値) で、
Verilator の `bit` では 0 になり、失敗にならない。ebmgen が検査を入れる所 (配列の長さ、共用体の腕、assert) は `BgnError` になる。

## 試験

unictest の runner `ebm2systemverilog` が、source ごとに 1 回 `verilator --binary` で全部の format を build し、format の名前を `+format=` で渡して動かす。
`UNICTEST_VERILATOR_JOBS` (既定 2) が `verilator -j` になる。全件 (2348 入力) は約 3960 CPU 秒で、CI は 2 つの part に分ける。Verilator 5.054 は CI の job が source から build し、`~/.cache/bgn-verilator` を cache に持つ (`rebrgen/src/ebmcg/ebm2systemverilog/dependency_setup.py`)。

## 生成できない .bgn

`rebrgen/src/test/` と `example/` の .bgn 498 個のうち、473 個は生成でき、Verilator の lint (`--lint-only`) を通る (2027-01-02、`rebrgen/save/sv_gen/check.sh` で数えた)。
残りの 25 個と理由は次のとおり。unictest ではこれらの入力は setup の失敗になり、結果 (PASS / FAIL) に数えない。

生成の誤りで止まる物 (22 個):

| 理由 | .bgn |
|---|---|
| byte に揃わない bit の書き込み (bit の組が byte の境で終わらない)。ebmgen の `--very-slow-bit-ops` で bit 単位の読み書きにする形が要り、ebm2systemverilog はまだ持たない (16 個) | src/test: `bit_array_even`、`bit_array_odd`、`bit_int`、`inline_format_bit_flags`、`partial_bit_union`、`routed_bits_open_arm`、`routed_bits_start_in_arms`、`very_slow_bit_ops`。example: `3gpp_mib`、`can`、`dq4`、`ripple`、`bzip2`、`deflate_block`、`sid`、`tlp` |
| f16 (半精度の浮動小数点)。SystemVerilog に型が無く、bit との写しもまだ書いていない (5 個) | src/test: `f16_values`、`float_cast`。example: `attestation_object`、`cbor`、`core_can_proto` |
| file の段の変数 (format の外の文)。package には文を書けない (1 個) | example: `feature_test/simple_binary` |

lint で止まる物 (3 個): 3 つとも file の段に文 (`for`、式) がある。package には文を書けないので、生成した code が構文の誤りになる。
この形の .bgn は format を持たない例 (AST の確かめ用) で、decode と encode の対象ではない。

| .bgn | 内容 |
|---|---|
| example: `ast_step/step1`、`ast_step/step2` | file の段の式 |
| example: `feature_test/for_in` | file の段の `for` |
