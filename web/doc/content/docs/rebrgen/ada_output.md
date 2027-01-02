---
title: "Ada の出力を使う"
weight: 10
---

# Ada の出力 (ebm2ada) を使う

`ebm2ada` が書く Ada の code を、利用者の program から使うための約束をまとめる。
出力は Ada 2022 で、GNAT 16.1 で確かめている。SPARK で証明できる形にしてあり、GNATprove 16.2 で測っている。
設計の理由は `rebrgen/docs/decisions/0075-ada-keeps-values-and-returns-a-status.md` にある。

## 作り方

出力は 1 つの file に複数の package が入っているので、`gnatchop` で分ける。

```sh
ebmgen -i packet.bgn -o packet.ebm
ebm2ada -i packet.ebm --package-name=Packets -o packets.ada
gnatchop -gnat2022 -w packets.ada
gnatmake -gnat2022 main.adb
```

| option | 意味 |
|---|---|
| `--package-name=NAME` | package の名前。既定は `Bgn_Format`。`.bgn` の `config.ada.package` でも決められる |
| `--no-runtime` | runtime の package `Bgn` を書かない。1 つの program に 2 つ以上の `.bgn` を入れる時、2 つ目からに付ける (`Bgn` の中身はどの `.bgn` でも同じ) |

## 例

<!-- ada_example.bgn begin -->
```
format Packet:
    kind :u8
    length :u8
    length <= 16
    data :[length]u8
    if kind == 1:
        extra :u16
```
<!-- ada_example.bgn end -->

<!-- ada_example.adb begin -->
```ada
with Ada.Text_IO;
with Bgn;
with Packets;

procedure Main is
   use type Bgn.Error_Kind;
   Data   : constant Bgn.Bytes := [1, 2, 16#AA#, 16#BB#, 0, 7];
   Input  : Bgn.Cursor := Bgn.Start (Data);
   Packet : Packets.Packet;
   Output : Bgn.Byte_Vector;
   St     : Bgn.Status;
   Done   : Boolean;
begin
   Packets.Decode (Packet, Data, Input, St);
   if not St.Ok then
      Ada.Text_IO.Put_Line (Bgn.Image (St));
      return;
   end if;
   if Packets.Has_Extra (Packet) then
      Ada.Text_IO.Put_Line ("extra =" & Packets.Get_Extra (Packet)'Image);
   end if;

   Packets.Set_Extra (Packet, 9, Done);  --  False if kind is not 1
   Packets.Encode (Packet, Output, St);
   if St.Ok then
      Ada.Text_IO.Put_Line ("bytes =" & Bgn.Byte_Vectors.Length (Output)'Image);
   end if;

   --  the last byte is not there yet
   Input := Bgn.Start (Data (0 .. 4));
   Packets.Decode (Packet, Data (0 .. 4), Input, St);
   if St.Kind = Bgn.Short_Input then
      Ada.Text_IO.Put_Line (Bgn.Image (St));
   end if;
end Main;
```
<!-- ada_example.adb end -->

出力:

<!-- ada_example.out begin -->
```
extra = 7
bytes = 6
Packet.extra: input ends: 2 bytes needed at offset 4, 1 left
```
<!-- ada_example.out end -->

## 型

| `.bgn` | Ada |
|---|---|
| `format` | `record`。代入すれば中身も複製され、解放は自動 |
| `u8` `u24` `i32` など | 幅以上で最小の `Bgn.U8` .. `Bgn.U64`、`Bgn.I8` .. `Bgn.I64`。幅に入らない値は encode が断る |
| `[n]T` で n が定数 | Ada の配列 |
| それ以外の配列 | `Vector` (u8 は `Bgn.Byte_Vector`)。添字は 0 から |
| `if` / `match` の中の field | `Has_X (Self)`、`Get_X (Self)` (前提は `Has_X (Self)`)、`Set_X (Self, Value, Done)` |
| `enum` | 数の型と定数。member に無い値も持てる |

名前は Ada の形 (`msg_type` は `Msg_Type`) にする。Ada の予約語や、大文字と小文字だけが違う名前とぶつかる時は `_2` のような数を付ける。

`.bgn` の `fn` が、ある時だけある field を読むなら、関数の前提にその条件が付く。呼ぶ前に何を確かめるかが宣言から分かる。

```ada
function Unmask (Self : Frame; B : Bgn.U8; I : Bgn.U64) return Bgn.U8
with Pre => (if Self.Mask = 1 then Has_MaskingKey (Self));
```

付くのは、`Self` と引数だけで言える条件に限る。関数の中の変数で決まる読み出しや、値を変えた後の読み出しの分は付かない。

`Has_X` と `Set_X` に前提は無い。条件に使う field がまだ無い値では、`Has_X` は `False`、`Done` も `False` になる。

`Set_X` は、その field がある条件が成り立たない時と、field の型が場合によって違う形式で値の種類が合わない時に、`Done` を `False` にする。

## 失敗: `Bgn.Status`

decode と encode は例外を使わず、`St : out Bgn.Status` で結果を返す。

| member | 中身 |
|---|---|
| `Ok` | 成功したか |
| `Kind` | 種類 (下の表)。成功なら `None` |
| `Path` | どこで。`Packet.data` のような format と field の名前 (`access constant String`、無ければ `null`) |
| `Message` | 何が。`check failed: length <= 16` など |
| `Needed` `Left` `Offset` | 入力か出力が足りない時の、要る byte 数、残っていた byte 数、その位置。他の失敗では `Needed` が 0。他の言語の `needed` は不足している byte 数なので、`Needed - Left` がそれに当たる |

`Bgn.Image (St)` は、これを 1 行の文にする。

| `Kind` | 意味 |
|---|---|
| `Short_Input` | 入力が途中で終わった。続きが来れば decode できるかもしれない |
| `Invalid` | 入力が正しくない。続きが来ても直らない。長さの決まった範囲 (`input.subrange(n)` など) の中で足りない時もこれ |
| `Bad_Value` | encode できない値 |
| `Short_Output` | 出力がこれ以上伸びない |
| `Unsupported` | 生成 code がまだできない事 |
| `Unspecified` | 種類が分からない |

続きを待つ program は `Short_Input` の時だけ待ち、初めから decode し直す。`Status` の見落としは普通の Ada の compiler では見つからないので、必ず `Ok` を見る。

`state` の値を長さなどに使う形式は、state を渡さずに呼ぶか、その値が無い state を渡すと、
`a value of the state that it needs is not there` の失敗になる。

`Data` が範囲の決まった入力の一部なら、`Bgn.Start (Data, Fixed => True)` で始めると、足りない時に `Invalid` になる。

## 評価の順

Ada は式の中の評価の順を決めていないが、生成した code は `.bgn` の左から右の順に評価する。`Self` か状態変数を変える `fn` を式の中で呼び、同じ式の別の部分がそれで変わりうる時、呼び出しは式の前の文になり、それより左の値は先に変数へ取る。`&&` `||` の右側と `?:` の片側の呼び出しは、要る時だけ行う。

## 例外になる場合

decode と encode の失敗は `Status` で返るが、次は例外になる (未定義の動作にはならない)。

- `Has_X` が `False` なのに `Get_X` を呼んだ
- 値だけを返す `.bgn` の `fn` の中の、0 での除算、配列の外の添字、無い field の読み出し (前提で分かる分は、前提の違反になる)
- memory が足りない (`Storage_Error` など。元の値は壊れない)

## 証明の範囲 (SPARK)

生成した package は `with SPARK_Mode` で、decode には位置の契約が付く。

```ada
Pre  => Bgn.Valid (Data, Input),
Post => Bgn.Valid (Data, Input) and then Bgn.Goes_On (Input'Old, Input);
```

`.bgn` の `fn` に前提が付く形式では、encode と decode の `Post` に、成功した後にある field も付く
(`and then (if St.Ok then Has_Value (Self))`)。decode に続けて `fn` を呼ぶ program は、前提を自分で確かめなくてよい。

GNATprove で全部証明できた package について言えるのは、実行時の誤り (範囲外の添字、溢れ、0 での除算、初期化前の読み出し、
無い field の読み出し) が起きない事と、位置が入力の中にあって後ろに戻らない事である。次は含まない。

- 内容の正しさ。例えば「encode した物を decode すると元に戻る」は契約に無い (unictest で試している)。
- `Vector` などの中身。access 型を使うので `SPARK_Mode (Off)` で、契約だけを信じる。中身は `rebrgen/test/ada_runtime/run.py` が動かして試す。
- memory が足りる事。

試験用の 321 個の `.bgn` を、GNATprove 16.2.0 の `--level=1`、1 つ 300 秒までで測った結果 (2027-01-02、commit ab4a38b5c の生成器):

| 結果 | 数 | 意味 |
|---|---|---|
| 全部証明できた | 230 | 上の 2 つの事が言える |
| 一部が証明できない | 41 | そのうち 23 個は残り 1 件だけ。誤りがあるという意味ではない |
| 時間切れ | 24 | 300 秒で終わらなかった。大きい形式か、分岐の中の bit 単位の field が多い |
| `SPARK_Mode => Off` | 19 | 下の理由で証明の対象にしない |
| 生成の時に断る | 7 | 「できない事」を見る |

時間切れを除いた検査は 27,323 件で、証明できないのは 229 件。多い理由は次の 5 つ。

- bit の組の中の添字 (64 件、2 個の形式)
- 繰り返しの中の、位置の条件 (42 件、23 個の形式)
- 読む前の、残りの長さの条件 (31 件、8 個の形式)
- 配列の要素を、長さを確かめずに読む (24 件、5 個の形式)
- ある時だけある field を `Has_X` を確かめずに読む (21 件、6 個の形式)

この 321 個のうち 73 個だけを 2026-12-30 の後に測った。他の 248 個は、生成した package が前に測った commit de4e2e683 の物と
1 byte も違わないので、その時の結果を使っている。73 個は、多くを 2 つ同時に測った。時間切れの線の近くの形式は、計算機の速さで結果が変わる。
memory は、1 つの証明でふつう 1 GB より少ないが、一番大きい形式 (`extended_binary_module.bgn`) は 5.5 GB を使った。

次の package は、先頭に `--  Not in SPARK: <理由>` と書いて `SPARK_Mode => Off` にする。普通の Ada としては使える。

- 自分を含む型がある
- 値を返しながら `Self` か状態変数を変える `fn` がある

自分の `.bgn` で測るには、生成した package に `gnatprove -P <project> --level=1` を使う。全部の試験用の形式は `rebrgen/test/ada_proof/run.py` で測れる。

## できない事

- byte に揃わない bit の並び。`unsupported write of 4 bit(s) that is not part of a byte aligned group` のような error で、生成の時に断る。
- stream からの decode。入力は全部 memory に置く。
- `Vector` の大きい入れ子では、要素を足す時に中身が段の数だけ複製される。件数には比例するが、深い入れ子では遅い。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`Get_Value (Self, State)` は `Get_Value (Self)`、`Has_Value (Self, State)` は `Has_Value (Self)`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
