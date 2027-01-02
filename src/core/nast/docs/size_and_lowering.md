# 幅の解析と lowering/ の開始 (2026-08-30)

## きっかけ

バックエンドを 1 本書いてみるところから始めたが、途中で方向が違うことが分かった
のでその記録も含む。順に: バックエンド (nast2go) を書く → 詰まった箇所を数える →
それが ebmgen の transform と一対一で対応すると分かる → バックエンドを畳んで
front end 側 (サイズ解析) と lowering/ に移す。

## 1. nast2go で分かったこと (削除済み)

`.bgn` から Go の struct と Decode/Encode を出すところまで書いた。udp.bgn は
gofmt / go vet / 往復 go test まで通ったが、example/ 180 本のうち go vet を通る
Go が出たのは 3 本 (cmsg / simple / udp)。

詰まった理由を数えると、ebmgen の transform の段と一致した:

| nast2go が止まった理由 | それを解いている ebmgen の段 |
| --- | --- |
| 非オクテット整数 59 | `merge_bit_field` + `lowered_dynamic_bit_io` + `bit_manipulator` |
| enum 35 | `add_cast_func` |
| 匿名フィールド 10 | `derive_property_setter_getter` |
| custom encode/decode 7 | `derive_encode_decode_wrapper` |
| 配列の代入 | `derive_array_setter` |
| offset 追跡 | `lower_runtime_state` |

つまり **AST から直に codec を書くと 13 段を各バックエンドの中で再導出することに
なる**。これは ADR 0003 (AST→IR→Code パイプラインの採用) がそもそもの出発点として
述べていることで、新しい発見ではない。`{{Unhandled node:...}}` の内訳は「次に
埋めるもの」ではなく **lowering に持っていくものの一覧**として読む。

バックエンドを書いたこと自体から取れたのは、生成器の成果ではなく**フレームワークの
穴**だった:

- `BaseContext` が Arena しか持たず、side table (Resolution / ConstantValue /
  Requirements / UnionLayout / FormatState) がバックエンドに届いていなかった。
  解析の段を回す意味が消費者に渡っていない状態。`ctx.tables()` を追加
- 長さが式の配列に「長さなし」と同じ経路を通していて、**黙って末尾まで読む
  Go を出していた**。コンパイルも通り一見動くので、往復テストを書くまで
  気付かなかった

`backends/go` は削除した。`backend/entry.hpp` / `newbackend.py` / knob 機構は残す。
2026-11-18 に共通の walker と lowering のデータの形の上で作り直した (§4 の「nast2go」)。

## 2. TypeSize 表

`bind/type_size.{hpp,cpp}`。段は `Stage::size` (evaluate の後、requires の前)。

```
kind = fixed    ビット数が定数。bits が有効
kind = dynamic  実行時に決まる。bits_expr に幅の式 (書けたとき)
kind = unknown  決まらない (末尾までの配列、循環、並びに出ない型)
```

**語彙を 3 つに絞った理由**: 最初の消費者 (ビット畳み込み / 連続 IO のまとめ) が
「固定で何ビットか」しか要らない。ebmgen の `SizeUnit` は 8 値あるが、
`BYTE_DYNAMIC` / `ELEMENT_DYNAMIC` / `DYNAMIC` の区別は「実行時のバイト数を
どう計算して出すか」のためで lowering の都合。解析の表に持ち込むと消費者の
いない語彙が増える。

**分岐に CFG は要らない**。binder が分岐ごとの field を `InnerStruct` 表に置いて
いるので、`StructUnionType` は各分岐を畳んで揃えば fixed。CFG が要るのは
ビット畳み込みの経路探索 (どの経路でも 8 の倍数に達するか) のほうで、これは
別の問い。

### symbolic (bits_expr)

幅が定数でないときは式として持つ。

```
UDPDatagram   64 + (8 * (header.length - 8))
Item          8 + (8 * len)
Uses          ((8 + bit_sizeof(items)) + 64) + (8 * n)
Var           8 + ((kind == 1) ? 16 : ((kind == 2) ? 32 : 8))
M (match)     8 + ((kind == 1) ? 8 : ((kind == 2) ? 16 : 32))
```

規則:

- **長さの式は元の木のノードをそのまま指す**。複製すると中の名前が Resolution
  表に載っていない別ノードになり、解決先を辿れなくなる。同じノードを 2 か所から
  指す形になるが、この式は木からは辿れず表からしか来ない
- **要素ごとに幅が違う配列は掛け算にしない**。全体は要素の幅の和であって
  `要素の幅 * 個数` ではない。和を書くには畳み込みが要るので、値の名前で呼ぶ
  (`bit_sizeof(items)`)
- **分岐で揃わない幅は三項**。条件は候補が持っているものを指す。既定の分岐が
  無ければ最後の腕は 0
- **型パラメータは `bit_sizeof(<T>)`**。monomorphize の前でも幅を運べる
- 合成した二項・三項・否定は `Paren` で包む。unparse は優先順位ではなく Paren
  ノードで括弧を出すので、包まないと綴りが嘘になる

### 測定 (example/ 180 本, 1827 型)

| | 数 | 割合 |
| --- | ---: | ---: |
| fixed | 657 | 36.0% |
| dynamic (式あり) | 574 | 31.4% |
| dynamic (式なし) | 14 | 0.8% |
| unknown | 387 | 21.2% |
| (うち畳み込みが要る配列) | 195 | 10.7% |

## 3. bit_sizeof

`sizeof` はバイト単位で、コーパスで既に著者が書いている
(`sizeof(<[16]u8>)` / `sizeof(T)` / `sizeof("WAVE")`)。単位を変えると壊れるので
ビット単位のほうを足した。

**別ノードにした理由**: `Sizeof` に単位フラグを足すと、フラグを見落とした消費者が
8 倍ずれた値を黙って返す。別ノードなら既定のハンドラに落ちて音が鳴る。
nast のノードが種別ごとに別型になっている構成とも揃う。

追加は parser 2 行 (`available` / `sizeof` と同じ名前一致の場所)、node 1 つ、
typer と unparse に各 1 分岐。

## 4. lowering/

**バックエンドが呼びたいときに呼ぶ変換の置き場。** 前に走るパイプラインではない。

規約 (`lowering/lowering.hpp`):

- 足すだけ。元の木は書き換えないし落とさない (`exit_and_reversibility.md` 規則 1)
- 合成ノードの loc は由来から (規則 2)
- 結果は由来をキーにした side table に置く。2 度呼んでも同じノードが返る (規則 3)
- **どこに置くかは返す側では決めない**

入っている規則:

| ファイル | 変換 |
| --- | --- |
| `conditional` | 三項 → if + 一時変数への代入 |
| `match_to_if` | match → if の連鎖 (比較の実体化を含む) |
| `predicate` | パターン → 述語 (OrCond / 範囲 / 素)、`a == (1..=10)` の展開 |

注意点:

- **宣言は合成しない**。nast の `VariableDefinition` は初期化子から型を取るので
  値なしの宣言が書けない。EBM は「型の既定値」ノードを持つので
  `tmp := default(T)` を作れる。宣言の書き方も言語ごとに違う
  (`var x T` / `T x;` / `let x;`) ので、名前と型を返してバックエンドに書かせる
- **比較は木に無い**。parse.cpp は match の分岐条件にパターンをそのまま置き、
  `kind == 1` を作らない。だから match→if の実体は比較の実体化であって
  詰め替えではない
- **範囲比較は展開するかどうかがバックエンドの判断**。Rust の
  `(a..=b).contains(&x)` のように native に書ける言語では意味を残したい
  (ADR 0035 の趣旨)。元の Binary は残したまま、要る言語だけが呼ぶ
- **既定の分岐は 2 通りの形で来る**。`else` は条件なしの `BodyStatement`、
  match の `..` は両端が空の `Range`。判定は `node/util.h` の `is_default_cond`

### IO の lowering (2026-08-31 開始)

nast には **IO の操作を表すノードが 1 つも無い** (89 ノード中 IO らしいのは
`StreamType` という型だけ)。「この field をここで読む」は暗黙で、
`FormatState.fields` の並びがそのまま読む順になっている = as_is モデル。
だから ebmgen の IO 系の段は移植ではなく、まず語彙を作る話になる。

前提のうち 2 つは揃った: 幅 (TypeSize) と要求 (Requirements)。

最初に入れたのは `int_bytes` (EBM の INT_TO_BYTE_ARRAY / ARRAY_TO_INT):

```
--- b :u16
decode: b = (u16(buf[o]) << 8) | u16(buf[o + 1])
encode:
  buf[o] = u8((b >> 8))
  buf[o + 1] = u8(b)

--- d :i16
decode: d = <i16>(((u16(buf[o]) << 8) | u16(buf[o + 1])))
encode:
  buf[o] = u8((u16(d) >> 8))
  buf[o + 1] = u8(u16(d))
```

符号つきは符号なしで合成してから落とす (そのまま OR すると上位バイトの符号
拡張が混ざる)。encode 側も右シフトを算術にしないため符号なしへ通す。

**これは他の規則と違い side table に載せない。** 出力が呼ぶ側の用意した
バッファ名に依存するので、由来のノードだけではキーにならない。由来ごとに
1 つ決まる変換 (conditional / match / range) は表に載せ、これは材料を受け取って
組み立てる道具、という線引き。

ADR 0045 は「backend が用意すべき IO ランタイムはバイト列の read/write
プリミティブ」と言っている。ここから素直に読むと、いま要りそうな原始ノードは
「バイト列を読む/書く」あたりで、シフト合成も境界検査もループも既存ノードで
書ける。int_bytes はその一番内側が新ノード無しで組めることの確認。
ただし今見えている範囲での話で、subrange / peek / offset のような要求
(Requirements の語彙にあるもの) を実際に降ろすと足りないものが出てくると思われる。

### field の読み書き (2026-08-31)

`lowering/field_io` が int_bytes の外側を組む。EBM の `ENUM_UNDERLYING_TO_INT`
と `ARRAY_FOR_EACH` に当たる:

```
--- kind :Kind
decode: kind = <Kind>(u8(buf[o]))
encode: buf[o] = u8(<u8>(kind))

--- varying :[count]u16
decode:
for i40 := 0; i40 < count; i40 = i40 + 1:
    varying[i40] = (u16(buf[o + (i40 * 2)]) << 8) | u16(buf[o + (i40 * 2) + 1])
```

**位置を進めるところは組まない。** 何バイト読んだかをどう持つかは IO の
表し方と密で、IR で一意にできないと EBM が一度撤回している (ADR 0008)。
「この位置から読む」形までを返し、位置の管理は呼ぶ側。配列の要素位置は
要素幅が固定のときだけ組める (`offset + i * 幅`) ので、要素が可変幅の配列は
組めない — 進みながら読む形になり、同じ理由で呼ぶ側の領分。

測定 (example/ 180 本、読み書きの対象になる field 7066 のうち):

| | 数 | | |
| --- | ---: | ---: | --- |
| 組めた | 4053 | 57.4% | |
| StructType | 1310 | 18.5% | 入れ子 format。呼び出しの語彙が無い |
| IntType | 1090 | 15.4% | バイト境界に乗らない幅 (u1/u2/u4 等)。畳み込み待ち |
| ArrayType | 503 | 7.1% | 要素が可変幅 / 末尾まで |
| EnumType | 50 | 0.7% | 下地の型が書かれていない enum |
| StrLiteralType | 47 | 0.7% | magic |
| その他 | 13 | 0.2% | bool / 関数型 / generic / inline struct |

**分岐が合成した同名 field (型が UnionType、769 件) は母数に入れない。**
名前解決のための人工物で、実際に読むのは分岐の中に並んでいる field のほう。
判定は `node/util.h` の `is_layout_field` — `bind/type_size` が二重計上を
避けるために既に持っていたものを共有した。

浮動小数は同じ幅の整数として並べ、値は `BitCast` で移す:

```
--- single :f32
decode: single = bit_cast<f32>((((u32(buf[o]) << 24) | ...) | u32(buf[o + 3])))
encode: buf[o] = u8(bit_cast<u32>(single) >> 24)
        ...
```

**`Cast` とは別のノードにした。** `<u32>(f)` は値の変換で、ビットの読み替えと
取り違えると 1.0 が 1065353216 になる。EBM は `CastType::FLOAT_TO_INT_BIT` /
`INT_TO_FLOAT_BIT` として cast の種類で持ち、`get_cast_type(dest, src)` が型から
導出している (convert/expression.cpp:139)。**その導出だと float→int は常に
ビット再解釈**になり、値として切り捨てる変換が表現できない。nast は
`bit_sizeof` / `IsLittleEndian` と同じく、見落としたら音が鳴る別ノードにした。
消費側の綴りは言語ごと (go は `math.Float32bits` / `Float32frombits`、
zig / c / llvm にもそれぞれの分岐がある)。

副産物: unparse が `EnumType` / `StructType` を綴れず
`/*unprintable type*/` を出していた。原文には宣言の名前が書かれ、これらの
ノードは typer が合成するものなので、今まで印字の対象にならなかった。
lowering がこれらへの cast を組むので、宣言の名前で綴るようにした。

### 入出力からバイトを出し入れする (2026-08-31)

`lowering/stream_io`。**言語が既に持っている語彙をそのまま使う**:

```
--- scalar :u16
fill:
buf[0] = input.get()
buf[1] = input.get()
drain:
output.put(buf[0])
output.put(buf[1])

--- varying :[count]u16          個数が式なら回す形になる
fill:
for b837 := 0; b837 < count * 2; b837 = b837 + 1:
    buf[b837] = input.get()
```

`input.get()` / `output.put(x)` は手書きの `fn decode` / `fn encode` が使って
いるもので、コーパスに 74 箇所ある (asn1 / avro など)。typer の
`type_of_stream_call` が扱っていて、`input.get()` は引数なしなら u8、型リテラルを
渡せばその型。ADR 0045 の言う「backend が用意すべき read/write プリミティブ」に
当たるものが、**言語側にも名前を持っている**ので新しいノードは要らなかった。

**文にして並べるのが要点。** `(u16(input.get()) << 8) | u16(input.get())` の
ように式へ直接置くと評価順の保証が言語ごとに違い、上位と下位が入れ替わりうる。
ebm2go の生成物が一時配列に読んでから合成しているのも同じ理由:

```go
tmp1154 := [2]uint8{}
io.ReadFull(tmp50, tmp1154[:])
s.World = (uint16(tmp1154[0]) << 8) | (uint16(tmp1154[1]) << 0)
```

だから `stream_io` (バイトを並べる) と `int_bytes` (並んだバイトから値を組む)
を分けてある。合成して初めて「読む」形になる。位置は `input.get()` 自身が
進むのでこちらでは数えない。一時配列の宣言は組まない (呼ぶ側の領分)。

### endian のスコープ (2026-08-31)

`bind/endian_scope.{hpp,cpp}`、段は `Stage::endian` (evaluate と size の間)。
結果は `FieldEndian` 表 (over Field)。

規約は rebrgen の `converter.hpp:462` に書かれているものに合わせた:

> `input.endian = ...` は**字句スコープ**。書いた文からその block の末尾まで
> 効き、呼び出しグラフを辿って入れ子 format には及ばない。block は format の
> 本体・fn の本体・if/match/loop の本体。トップレベルの代入は block では
> ないので、そこから先のファイル全体に効く。

強さの順は 型に綴られたもの > スコープ > big (言語の既定)。

**値は定数とは限らない。** example/ に動的な代入が 12 箇所ある:

```
bpf.bgn:87     input.endian = endian.is_big ? config.endian.big : config.endian.little
elf.bgn:18     input.endian = endian == Endian.LittleEndian ? config.endian.little : config.endian.big
omg_cdr.bgn:47 input.endian = endian.is_little_endian
```

表はこのとき**式ではなく代入 (SpecifyOrder) を指す**。式は代入の位置で 1 回
評価されるものなので、field ごとに展開すると (a) 参照している field が先に
進んでいれば別の答えになり、(b) 同じ三項を field の数だけ焼く。EBM が
ENDIAN_VARIABLE という文に落としているのも同じ理由。

判定を専用ノードにするかどうかについて: EBM の
`IS_LITTLE_ENDIAN{endian_expr, little_endian_value}` の `endian_expr` は式では
なく ENDIAN_VARIABLE 文への参照で、実質「その変数 == little」である。専用な
のは左辺が普通の式でないためで、比較そのものは普通の比較。加えて格納される値
の型が揃っていない (bpf/elf は列挙、omg_cdr は bool) ので、どの値が little か
を持つ必要がある = `little_endian_value`。**代入の位置で正規化すれば**
(「little か」の bool か正準の列挙値に落とす)、判定は定数との普通の Binary に
なり、語彙の追加は要らなくなる。

なお ebmgen の動的 endian は未完で、コードにそう書いてある
(`converter.cpp:45-63`): `set_on_function()` が呼ばれないため
`current_dynamic_endian` が入らず、IS_LITTLE_ENDIAN が endian_expr 無しで
作られ、**動的 endian が全部 native として生成される**。写せる実装は無い。

値の判定は**列挙メンバの名前**で行う (`config.endian.little` の解決先が
組み込み `endian` 列挙の `little`)。畳んだ整数を使うと列挙の並び順に依存する。

元実装 (middle/typing.cpp:1993) はトップレベルの最後の 1 つをファイル全体に
効かせる。こちらは書かれた位置から効かせる。トップレベルの指定が全 format より
前にあるコーパスでは同じ結果。

測定 (example/ 180 本, 7090 field): big 6271 / little 641 / native 97 /
dynamic 81。

`int_bytes` はバイト順を引数で受け取る (渡さなければ型に綴られたもの)。
**組めるのは big と little だけで、他は null を返す。** 決まらない場合が
2 つあり、EBM の `IS_LITTLE_ENDIAN` はその両方を兼ねている:

- `native`: ターゲット上の静的な値。生成器には決められないが、ターゲットの
  コンパイラには決められる (rust `cfg!(target_endian)` / C++
  `std::endian::native` / C `#if BYTE_ORDER`)
- `dynamic`: 実行時の値。代入の位置で 1 度だけ評価した変数を読んで選ぶ

構造はどちらも「両方の順で組んだものと選択子を渡し、選ぶのは相手」で同じ。
`combine_int_either` / `split_int_either` がその形:

```
--- offset :u16          (input.endian = config.endian.native の下)
decode: offset = isLittle ? ((u16(buf[o + 1]) << 8) | u16(buf[o]))
                          : ((u16(buf[o]) << 8) | u16(buf[o + 1]))
encode:
if isLittle:
    buf[o] = u8(offset)
    buf[o + 1] = u8((offset >> 8))
else:
    buf[o] = u8((offset >> 8))
    buf[o + 1] = u8(offset)
```

判定は `IsLittleEndian` ノードとして置く。**綴りはバックエンドが決める。**
式に落とせないからノードにしてある: 実行時の順なら「代入の位置で材料化した
変数との比較」だが、native の判定は `cfg!(target_endian = "little")` のような
**ターゲット言語のテキスト**で、nast の式にならない。ノードのまま渡して綴りを
emit まで遅らせる。

```
--- a :u16                          (input.endian = config.endian.native)
decode: a = is_little_endian() ? <little> : <big>

--- c :u32                          (input.endian = order.is_big ? .. : ..)
decode: c = is_little_endian(order.is_big ? config.endian.big : config.endian.little) ? <little> : <big>
```

区別は `order` が空かどうかに置いた (空 = native)。EBM の `IS_LITTLE_ENDIAN`
と同じ場所で、`endian_expr` が空かどうかで分けている。ノードが持つのは式では
なく**代入**なので、バックエンドは代入の位置で材料化した値を読む
(式を field ごとに焼き直さない)。

`is_little_endian(...)` には .bgn の構文が無いので、この綴りは再 parse を
通らない。合成専用のノードは全部そうなるので、lowering が増えれば同じものも
増える。往復の検証が踏まないのは、合成ノードが木からは辿れず side table から
しか来ないため。unparse の保証は「parse が組んだ木の範囲で再 parse できる」
であって、木全体ではない (`parse/unparse.h` に明記した)。

EBM も同じ切り分けで、
`add_endian_specific` (converter.cpp:208) が native と dynamic を 1 つの経路に
まとめ、`IS_LITTLE_ENDIAN` の中身を言語側へ委ねている:

```cpp
const auto is_native_or_dynamic = endian.endian() == native || endian.endian() == dynamic;
if (is_native_or_dynamic) { ... EBM_IF_STATEMENT(res, is_little_ref, then, else); }
```

区別は `endian_expr` が空かどうかに押し込まれている (native なら空)。
消費側は空なら knob の文字列、そうでなければ変数比較:

```
rust    cfg!(target_endian = "little")
c/cpp   (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
python  sys.byteorder == 'little'
java    (java.nio.ByteOrder.nativeOrder() == java.nio.ByteOrder.LITTLE_ENDIAN)
llvm    ""                                  ← 空 = 未対応の目印に落ちる
```

当初 `native` を big として組んでいた (`effective != Endian::little` の判定)。
コーパスに 97 field ある。

### ebmgen の lowering 一覧 (2026-08-31 時点の棚卸し)

移す先を選ぶときの地図。3 系統ある。

**(a) `transform/` の 13 段** — 全員に対して 1 度走るパイプライン。

```
flatten_io_expression
lowered_dynamic_bit_io (read/write, CFG 使用)
merge_bit_field
vectorized_io (read/write)
derive_property_setter_getter
add_cast_func
derive_array_setter
derive_encode_decode_wrapper
propagate_io_input_desc
lower_runtime_state
[derive_very_slow_bit_ops]        フラグ付き
remove_unused_object
```

**(b) `LoweringIOType` 10 種** — READ_DATA / WRITE_DATA に付く形。

| | nast | |
| --- | --- | --- |
| `INT_TO_BYTE_ARRAY` | ✔ `int_bytes` | |
| `ENUM_UNDERLYING_TO_INT` | ✔ `field_io` | |
| `ARRAY_FOR_EACH` | ✔ `field_io` | |
| `STRING_FOR_EACH` | — | magic の各バイト (組めない field 47) |
| `FLOAT_TO_BYTE_ARRAY` | — | ビット列との相互変換 (20) |
| `STRUCT_CALL` | — | 入れ子 format の呼び出し (1310) |
| `BIT_FIELD_TO_BIT_SHIFT` | — | ビット畳み込み。CFG が前提 (1090) |
| `VECTORIZED_IO` | — | 連続する固定長のまとめ |
| `SCAN_UNTIL` | — | 末尾まで読む |
| `MULTI_REPRESENTATION` | — | 複数形を並べて選ばせる (ADR 0011) |

**(c) `lowered_expr` を持つ式** — 意味のノードと展開形を両方持つもの。既定の
visitor が展開形を出しているのは 6 種
(`default_codegen_visitor/visitor/Expression_*` にある):

| | nast |
| --- | --- |
| `CONDITIONAL` → `CONDITIONAL_STATEMENT` | ✔ `conditional` |
| `RANGE_EQUAL` → `a <= x && x <= b` | ✔ `predicate` の `lower_range_compare` |
| `AVAILABLE` | ✔ `available` (修飾は `WithReceiver`。腕が真偽値なので `\|\|` / `&&` に畳む) |
| `ENUM_IS_DEFINED` | ✔ `enum_defined` |
| `GET_STREAM_OFFSET` | — RuntimeState の読み (ADR 0039) |
| `MAX_VALUE` | — その型の最大値 |

**field の引数** は上の 3 系統のどれでもなく、`convert_field_serialize` が
直に組んでいる。nast は 2026-09-02 に `field_io` へ入れた。位置で書かれたもの
と名前つきで意味が別で、名前つきは 5 種類ある (原実装の振り分けは
`middle/typing.cpp:1774-1868`)。コーパス 180 本の内訳:

```
引数つき field 404
├ 位置指定 193      期待値。IntType 155 / EnumType 33 / StructType 4 / ArrayType 1
│                   うち 135 が assert 込みで組める (残りは型の側が未対応)
└ 名前つき 211
  ├ input      186  読む先の付け替え。全部 input.subrange(..)   sub_byte_length
  ├ vbr.len      9  呼ぶ先 (format VBR) の state へ代入          assigns
  ├ config.type  7  ビット列をこの整数型として表す               type_map
  ├ input.align  5  この位置で境界に揃える                       alignment
  ├ qstate.enable_length 2  同じく呼ぶ先の state                 assigns
  ├ input.peek   1  進めずに覗く                                 peek_value
  └ input.xor    1  原実装も知らない名前。Metadata で生成器に届く (後に input = input.map(..) に置き換えて消した、ADR 0068)
```

右端は原実装の `FieldArgument` のどのフィールドに入るか。名前つきはどれも
バッファと位置そのものを差し替えるので `field_io` の線引きの外にあり、
組めない側に入れる (probe の `組めない (引数)` 213 = 名前つき 211 +
位置指定が 2 つ以上 2)。

位置指定は `assert(field == 期待値)` になり、読む側は読んだ後、書く側は書く前
に置く (ebmgen も同じ向き)。**配列の field に付いたときは要素と比べる** —
`[20]u8(0)` は 20 要素すべてが 0 の意味で、原実装が `repeat` mapping と
呼んでいるもの。期待値そのものが配列なら全体と比べる (`direct`)。書かれ方では
決まらないので期待値の型で分ける。位置指定が 2 つ以上ある `u8(7,128..255)` は
「どれかに一致」(`some_candidate`) で、比較 1 つには落ちないので組めない。

marker 系はほかに `FIELD_STORE` (ADR 0032)、`ENDIAN_VARIABLE`、
`IS_LITTLE_ENDIAN` (nast にノードを足した)、`INT_TO_ARRAY` / `ARRAY_TO_INT`。

nast にある残りは match→if (ebmgen だと `derive_match_lowered_if`) と
`stream_io` (バイトの出し入れ)。手を付けやすいのは `STRING_FOR_EACH`、
重いのは `STRUCT_CALL` と `BIT_FIELD_TO_BIT_SHIFT`。`AVAILABLE` と
`ENUM_IS_DEFINED`、field の位置引数 (期待値) は 2026-09-02 に済んだ。

### 真偽値の三項は論理演算に畳む (2026-09-02)

`branch_chain` (`lowering/predicate.hpp`) は分岐の候補を後ろから三項に積む。
`available` はその値が真偽値なので、畳まないと
`(kind == 1) ? true : ((kind == 2) ? true : false)` が出る。`Builder::cond` が
腕の真偽リテラルを見て論理演算にする:

```
c ? true : x     ->  c || x
c ? x : false    ->  c && x
c ? false : x    ->  !c && x
c ? x : true     ->  !c || x
c ? true : false ->  c
c ? false : true ->  !c
```

上 4 つは `x` を評価するのが「c がその向きに転んだとき」だけで、三項と評価の
順も回数も変わらない。**両腕が同じリテラルのときだけ c の評価が消える**ので、
そこは `node/util.h` の `is_side_effect_free` が通ったときに限る。副作用を
持ちうるのは呼び出しだけだが、`<u8>(x)` の型変換も木の上では Call なので
callee が TypeLiteral のものは除く。

コーパス 180 本の `available` 13 件は全部これで式のまま出るようになった:

```
before  (kind == 1) ? true : ((kind == 2) ? true : false)
after   (kind == 1) || (kind == 2)

before  (a == 1) ? ((b == 2) ? true : false) : false
after   (a == 1) && (b == 2)
```

サイズの `branch_chain` (値が整数) は畳まないので変わらない。三項 2517 件は
全部整数か enum で、真偽リテラルの腕を持つものは元の木には 1 つも無い。

### 値 knob と合成名の規約 (2026-08-31)

**knob はノードに紐づける。** `nodes.json` のノードが `knobs` を持ち、
`gen/backend.py` が `backend/config.hpp` を生やす。出力もノードごとに入れ子:

```cpp
ctx.config().IsLittleEndian.native_endian_check = "cfg!(target_endian = \"little\")";
```

knob は「そのノードのハンドラに付いた追加のつまみ」なので、宣言もハンドラの
隣にある。フックを書かずに済ませられるものはここに置く — 言語差の大半は
「どう綴るか」であって「どう辿るか」ではない (rebrgen 実測: 既定フック 103 本
に対し言語側のフック 3〜30 本、knob 設定は 50〜83 件)。1 つの言語にしか無い
ものは LangConfig に置き、3 言語で同じものを書いたら上げる (ADR 0016)。

ノードに紐づかない設定 (今のところ `--unhandled` の扱いだけ) は
`nodes.json` の `backend_config` に書く。生成器が特定のフィールド名や enum を
知らずに済むよう、そちらも宣言から出す。

最初の実例が `IsLittleEndian` の 2 つ。既定ハンドラは native の綴りを knob から
取り、空なら**黙って big と決めつけず未対応の目印に落ちる** (ebm2llvm が
`native_endian_check = ""` で同じことをしている)。

**合成した変数は由来のノードから決まる鍵で指す** (`node/util.h` の
`derived_name`)。`tmp` / `endian` / `i` / `b` などが同じ規約で、後からその変数を
指したい側は同じ関数を呼べばよい。EBM は `ctx.identifier(ref)` という登録簿で
これをやっているが、由来が決まれば鍵も決まるので登録は要らない。この文書の
`endian<id>` / `bits<id>` はこの鍵のこと。

**生成物の名前は鍵ではなく `backend/names.hpp` の `LocalNames` が決める** (2026-12-25、
nast2go と nast2ts で共通)。鍵の id は file 全体の通し番号で、そのまま出すと .bgn の
1 か所の変更で後ろの名前が全部ずれるため。

- 名前は「役割 + field の名前」(`inSrcPort`)。field が無ければ役割だけ (`tmp`)。配列の要素
  などは番号を続ける (`valueFlags0`)
- 同じ関数の中で他の名前と重なる時だけ、2 からの番号を付ける (`inV2`)。番号は関数の中だけで
  決まるので、他の関数や format の数に依らない。同じ関数の中では、重なる名前を持つ field を
  足すと後ろの番号が動く
- 避ける名前: 予約語、組み込み、import する package、受け手と引数、固定の綴りの変数
  (`fixed_names`)、module 直下の fn / 定数 / enum、その関数の利用者の局所変数と state
- 綴る所は `names.of(鍵)` を引く。木に入れる参照は鍵のまま (綴りは関数ごとに違う)
- 利用者の局所変数と定数の名前は `local_name` で、予約語などと重なれば `_` を付ける。
  利用者の名前どうしの重なり (`len` は `len_` になるので、`len_` もある場合) はまだ見ていない
- import した file の物は、import する側と同じ 1 つの名前空間に出る。別の file の物と綴りが
  同じになる物だけ、file の名前を頭に付ける (`lib.bgn` の Part は lib_Part。それも使われていれば
  番号を足す。ebmgen と同じ)。根の file が元の名前を持つ。format / enum / state は
  `separate_module_types`、fn と定数は `separate_module_names`。1 つの file の中で重なる物は
  断るまま (ctest の values の `import_types` / `import_names` / `inline_format`)
- 試験: ctest `nast2go_local_names` / `nast2ts_local_names` (わざと重ねた入力の値と、関係の無い
  format を足しても既存の宣言の code が変わらないこと)

実行時に決まるバイト順は `lowering/endian_variable` が代入の位置で
`endian<id>` に落とし、`IsLittleEndian` の既定ハンドラがその名前を読んで
`endian<id> == <little_endian_value>` を出す。

### レシーバ (self) (2026-08-31)

**原文の木にレシーバは無い。** `data :[len]u8` の `len` は裸の `Reference` で、
`Resolution` に解決先が `Field` だと載っているだけ。生成コードでは `t.Len` の
ようにレシーバが要るのに、「ここに要る」という印が木のどこにもない。

最初は綴る側で足していた (「参照の解決先が `Field` なら前置する」)。2026-09-01 に
**束縛の段で木に実体化する**ほうへ移した — 下の「self を木に実体化した」を参照。
形を 1 つに揃える理由はどちらでも同じで、原文から来た参照と合成した参照が
違う形だと、**1 つの式の中で同じ意味のものが 2 つ**並ぶ:

```
((8 + bit_sizeof(self.items)) + 64) + (8 * n)     ← 一度こうなった
                    ^^^^ 合成                ^ 原文
```

**レシーバを使うのが普通なので、フックではなく knob で吸収する。** 既定の
`MemberAccess` / `Self` ハンドラが `Self.spelling` + `MemberAccess.separator` で
綴る。綴りが違うだけの言語は 2 つの文字列を申告すれば済む:

```cpp
ctx.config().Self.spelling = "t";          //  t.bytes.length
ctx.config().MemberAccess.separator = ".";
```

`Self.spelling` が空なら黙って名前だけ出さず、未対応の目印に落ちる。

**separator は深さに依らず一律で、レシーバだけ別の綴りにはしない。** 一度
`--self self --sep '->'` を「C 系の形」として出したが、これは継ぎ目が 1 つの
ときしか合っていない:

```
bytes.length   →   self->bytes->length     ← --sep '->' (壊れる)
bytes.length   →   (*this).bytes.length    ← 参照外しを spelling に畳む
```

レシーバの次は普通の member なので、hop ごとに `->` を選ぶ余地はない。参照外しが
要る言語は **spelling 側に畳む** (`(*this)` / `(*self)`)。ebm2cpp が
`config.self_value = "(*this)"` にして `MEMBER_ACCESS` の綴りを `.` 固定に
しているのと同じ形で、あちらはそもそも separator を knob にしていない。

見るには `nast_backend <file.bgn>` (既定は `--self '(*this)' --sep .`)。左が
原文の綴り、右が生成側の綴りで、変わったものだけ出る。

EBM は変換の時点で `MEMBER_ACCESS{base: SELF}` に実体化している。あちらは
変換が式を作り直す立場なので揃えられるが、こちらは原木を残す立場なので
揃える先が逆になる。綴りが言語ごとなのは同じ (`MEMBER_ACCESS` は共通化不適と
測定済みのグループ)。

**この差は `available` の解決で効く。** `available(field)` (裸) と
`available(a.b.field)` (修飾) では gating 条件を別の base に載せ直すかどうかが
変わるが、EBM は変換で裸の Ident も `MEMBER_ACCESS{base: SELF}` にしてしまう
ので、変換後の形では区別できず、変換前の AST を見に行っている
(`ebmgen/convert/expression.cpp` の `convert_expr_impl(Available)`)。木にレシーバを
実体化しないというのは、その区別を最後まで残すということでもある。実装するとき
`Available.target` にレシーバを足さないこと。

### ebmgen のレシーバ機構 (2026-08-31 に読み直し)

「なぜ EBM は変換時にレシーバを実体化したのか」を追った。理由は **レシーバが
一定でないから**で、機構は 2 段になっている。

**1. スコープのスタック (`ConverterState::self_ref`)** — 「今の self は何か」。
`set_self_ref` は RAII で元に戻す。切り替わるのは:

| 場所 | self | 出典 |
| --- | --- | --- |
| `Format` の変換に入る | `SELF` | `statement.cpp:753` |
| variant の腕の block | その腕の accessor 式 | `handle_variant_alternative` (`statement.cpp:517`, `564`, `1022`) |
| property の getter/setter | その property のレシーバ | `statement.cpp:1206` |
| `MemberAccess` の member 側 / enum member | 無し (`nullopt`) | `expression.cpp:525`, `583` |
| state variable / 関数ローカル | 付けない (`is_state_variable` / `has_parent`) | `expression.cpp:421` |

腕の中で self が変わるのは、EBM では分岐の field の **保存場所が腕の struct の
中** だから。`self.name` では届かない。

**2. 宣言ごとの表 (`self_ref_map`)** — 「その宣言はどこに居るか」。
FIELD_DECL を変換するたびに `MEMBER_ACCESS{base: その時点の self, member: 名前}`
を記録する (`statement.cpp:1178-1236`)。参照 (Ident) を変換するときは、
**使用位置の self ではなく宣言の記録の base** を取る (`expression.cpp:421-434`)。
腕の中で宣言された field を腕の外から参照しても正しい経路になるのはこれ。

**3. `on_available_check` フラグ** — 修飾された `available(a.b.field)` の gating
条件だけは、宣言側の base を無視して `a.b` を使う。宣言の記録が勝つと
`header.flag.padding` が variant の下に潜ってしまう (`expression.cpp:926-`)。

ADR 0027 (inner-anon accessor relocation) は同じ問題の生成側で、accessor の
body が外側の field を参照するので、レシーバは内側 struct ではなく外側でないと
解決できない、という話。

**nast との対応。** 構造的に起きないもの:

- state variable は `StateVariable` という別のノードなので、`Field` を見る判定に
  最初から掛からない
- `MemberAccess.member` は `Ident` であって式ではないので、member 側を参照と
  して綴る経路が無い

**関数ローカルは起きた。** `x := 1` は `VariableDefinition` で Field ではないが、
**`y :u8` は format の中でも関数の中でも同じ `Field`** で、木の形が同じ。
「解決先が Field なら前置」だけでは関数の中の宣言まで `(*this).y` になる。
ebmgen が `has_parent` (= 宣言の belong が function でない) で外していたのは
これで、nast も同じ区別が要った。

持ち主は `Field.belong` に置く。`belong` は元の AST では `Member` にあり
(Field も Member だった)、nast では body を持つ側 (`NamedBodyStatement`) と
`BodyStatement` / `MatchBranch` / `EnumMember` / `TypeParameter` にだけ残って
いた。Field に無かったのは移植の取りこぼしで、parse.cpp には
`// field->belong = state.current_member();` がコメントのまま残っている。
持ち主を追う機構 (`enter_member`) ごと落ちていたので、`parse_indent_block` が
既に受け取っている `scope_owner` から辿り直した — 名前と body を持つもの
(format / state / fn) だけを持ち主にし、分岐の block では変えない。

判定は `belong` が `Function` かどうか。ebmgen の `has_parent`
(= 宣言の belong が function でない) と同じ形になる。corpus では 2 箇所
(`llvm_ir.bgn:52` の `f :VBRField`、`zip.bgn:93` の `pkt :Section(...)`) が
誤ってレシーバを付けていた (参照 4 件、2683 -> 2679)。確認は
`testdata/receiver.bgn`。

残る 1 つが本題で、**分岐の中の field の保存場所**。nast は binder が名前ごとに
format 直下の union field を作るので、参照の解決先は使用位置で変わる:

```
if k == 1:
    v :u8
    w ::= v + 1     # ここの v -> 分岐の中の Field
z ::= v + 2         # ここの v -> format 直下の union field
```

(Resolution 表で確認: 同じ `v` が別の Field を指す。) 平らに持つバックエンドなら
どちらも `self.v` で正しい。variant で持つバックエンドでは内側のほうに腕の経路が
要る — つまり ebmgen の `self_ref_map` に当たるものが、変換順ではなく
`UnionLayout` の決定から要る。今のレシーバ規則が答えられるのは平らな場合まで。

### available (2026-08-31)

`available(x)` は「その field を宣言した分岐を通ったか」を訊く述語で、答えは
**その分岐の条件そのもの**。材料は binder が置いた `UnionType` — 分岐ごとに
宣言された同名 field を 1 つにまとめるとき、候補に「その分岐の条件」と
「その分岐にその field があるか (無ければ null)」が並んでいる。要るものは
既に木にあり、ここの仕事は畳み方だけ:

```
match kind:
    1 => value :u8
    2 => value :u16

available(value)       ->  (kind == 1) ? true : ((kind == 2) ? true : false)
available(value,u16)   ->  (kind == 1) ? false : ((kind == 2) ? true : false)
```

畳む形は幅の場合分けと同じなので、`lowering/predicate` の `branch_chain` に
出して両方から呼ぶ (`type_size` にあった同じ折り畳みは消した)。候補の型が
違うだけで、`cond` を持ち値を返せれば同じ規則で畳める。

**第 2 引数の型。** `available(x, u8)` は「今どちらの候補か」を訊く形
(`example/coap.bgn`)。候補の型が一致する分岐だけが真になる。nast の parser は
これを落としていた (`first_argument` しか見ていなかった) ので、
`Available.selected_type` に拾い、unparse も綴るようにした。ebmgen 側では
`expected_type` を読んでいる箇所が rebrgen に 1 つも無く、u8 の問いと u16 の
問いが同じ式になる。

**入れ子の分岐。** 分岐の中の分岐で宣言された field は、候補の field 自身が
また `UnionType` になっている。内側まで降りて掛け合わせる:

```
if a == 1:
    b :u8
    if b == 2:
        c :u8

available(c)  ->  (a == 1) ? ((b == 2) ? true : false) : false
```

外側の条件だけで答えると `a == 1` で真になってしまう。ebmgen の
`convert_expr_impl(Available)` は候補の field が null かどうかだけを見ていて
降りない。

**修飾された target (`available(lab.pointer)`) は WithReceiver で包む** (2026-09-02)。
候補の条件は内側の format の field を指しているので、そのまま綴ると self に
対する参照になる。`WithReceiver{receiver, expr}` は「この中の Self は receiver」
という包みで、綴る側 (unparse / バックエンドの既定ハンドラ) がレシーバを
スタックで持ち、`Self` に出会ったら積まれているものを綴る。**式は複製しない。**

```
available(lab.pointer)        -> (lab.prefix == 0b11) ? true : false
available(labels[i].pointer)  -> (labels[i].prefix == 0b11) ? true : false
available(opt.value)          -> (opt.kind == 1) ? true : ((opt.kind == 2) ? true : false)
```

複製する案 (`Self` の葉を差し替えた新しい式を作る) を採らなかったのは、
side table が 17 本あってコピー先には付いてこないため — `Resolution` の
再登録に加え、`ConstantValue` の欠けた式を「畳み込み済み」と読む側が出る。
包む形なら表は無傷で、知らない消費者は未対応ノードとして音が鳴る。

**base が式なので、綴りでは複数回出る** (`lab.a == 1 && lab.b == 2`)。
一時変数に束ねるには文の書き出し先が要る (ebmcodegen の `WriterManager` =
文のフックが積む一時 writer のスタック)。実際に使うバックエンドが出た時点で
同じものを足す。

**取りこぼしが 2 つあった** (どちらも今回の実装で判明):
`bind/receiver` は所有辺しか辿っておらず、(1) weak の指す先を差し替えて
おらず、(2) 表からしか指されていないノード (binder が作る union field と、
その `UnionType.cond` が持つ match の主語) に届いていなかった。前者は木から
外れた参照を指し続け、後者は綴る側がレシーバ無しの参照を見る。どちらも
「同じ名前が self 越しでもそうでなくても同じに綴れる」ぶん、実体化した
直後には見えなかった。

測定 (`nast_probe lower example/*.bgn testdata/*.bgn`):

```
available -> 式        21
available (組めない)    0
```

### 「平らな場合まで」の実物 (2026-09-01)

レシーバの節の「今のレシーバ規則が答えられるのは平らな場合まで」の、平らでない
側の実物。既存の生成器はどちらも分岐の field を腕ごとの struct に入れている。

`save/go/simple_case.go` (ebm2go):

```go
type tmp1109 struct { VarField1 []uint8 }
type tmp1112 struct { VarField2 []uint8 }
type Variant446 interface{ isVariant446() }

type Simple struct {
    Hello uint8          // 直下の field は平ら
    ...
    tmp804 Variant446    // 分岐の field はこの下
}
func (s *Simple) VarField1() *[]uint8 {
    if s.bitField1() == 0 {
        tmp1111, ok := s.tmp804.(*tmp1109)
        ...
```

`save/rust/http2.rs` (ebm2rust):

```rust
pub struct Struct983 { pub settings: Vec<Setting> }
pub enum Variant272 { None, V0(Struct2956), V1(Struct983) }
pub struct Struct564 { pub tmp570: Variant272 }
```

つまり分岐の中の field の置き場は `self.VarField1` ではない。直下の `Hello` は
平らなので `self.Hello` で合う — 今の規則が答えられているのはそちらだけ、という
意味。

### Field と分岐の対応 (2026-09-01 に確認)

**腕 → field はある。** `InnerStruct` (over `BodyStatement`) が分岐の block ごとの
field と assert を持ち、`StructUnionCandidate` が `{cond, inner_struct}` で腕と
その block を結んでいる。`binder.hpp:99-110` が blocks と 1:1 で候補を作り、その
型を持つ匿名 `Field` を format 直下に置く。`type_size.cpp:260` が既にこれを使って
分岐の幅を畳んでいる (「分岐に CFG は不要」の根拠)。

**field → 腕の逆引きは無い。** `Field.belong` は format / state / fn までで、
分岐の block では持ち主を変えない。導出するなら index 経由:

```
UnionType.candidates[i].field == 探している Field となる i
UnionType.base_type -> StructUnionType
StructUnionType.candidates[i].inner_struct       -> その腕の BodyStatement
```

index は揃う。`UnionType` 側は宣言の無い分岐に cond だけの pad を入れるため
(`binder.hpp:143-155`)。ただし**末尾の不在は pad を入れない**ので長さは短く
なりうる。整合するのは prefix まで。

### union 越しのメンバアクセス (未実装の構想)

`UnionType.member_candidates` (`vector<Node<Field>>`) は宣言と生成コードと wire に
だけあり、`bind/` `lowering/` `parse/` のどこも読み書きしていない。由来は
「UnionType のメンバアクセスをまた UnionType にしようとしていた頃の名残」
(2026-09-01)。想定していたのはこの形:

```
format PayloadA: len :u8  / payload :[len]u8
format PayloadB: len :u16 / payload :[len]u8

format Usage:
    tag :u8
    if tag <= 10: payload :PayloadA
    else:         payload :PayloadB
    utf.isUTF8(payload.payload) == true
```

`payload.payload` の実体を置く場所。要素が `Node<Field>` なのは、その先が
`field :UnionType` になっていてそこをまた辿る想定だったため。cond は親の
`candidates` と index で並ぶ (`UnionLayout` の member_types / cluster_types と
同じ並行ベクタの形)。

**今の挙動。** `typer.cpp:410` は union 越しのアクセスを common_type に剥がして
から引く (元実装の `lookup_union` と同じ)。`common_type` に StructType 同士の
分岐は無く `typer.cpp:569` で nullref に落ちるので、上の例は型が付かない。

**分配のほうが強い理由。** base の候補 `PayloadA` / `PayloadB` に共通型は無い
(UnionLayout で uncommon) が、メンバ側の候補 `[len:u8]u8` と `[len:u16]u8` は
どちらも `[..]u8`。**base に共通型が無くてもメンバには共通型がありうる**。
剥がしてから引く順序だとここで落ちる。

畳む機構は既にある — `lowering/predicate` の `branch_chain` を `available` と
`type_size` が共有している。メンバアクセスは同じ fold の「値」インスタンスで、
3 つ目の呼び出し側になる。

**需要。** コーパスの union 995 件のうち uncommon は 22 件だが、未型付けの残りは
fixture 等で説明が付く = uncommon union 越しのメンバアクセスはコーパスに無い。
コーパスが要求している穴ではなく、言語として書けるようにしたい機能の側。

**出口は `available` の修飾ケースと同じ。** 分配して得られるのは分岐ごとの式で、
綴るには腕の経路が要る。載せ替えの機構を 1 つ決めれば両方片付く。

### self を木に実体化した (2026-09-01、`bind/receiver`)

レシーバの節は「付けるのは綴る側」で書いていたが、名前解決の後に木を書き換える
ほうへ移した。`Reference` のうち解決先が「レシーバを取る field」のものを
`MemberAccess{base: Self, member: 同じ Ident}` に差し替える。

**規則には抵触しない。** 「原木を書き換えない」は lowering の規約
(`lowering/lowering.hpp` / `exit_and_reversibility.md` 規則 1) であって、
フロントエンド全体の禁止ではない。parse は既に書き換えている — 引数の `x = y`
を `NamedArgument` へ (`parse.cpp:833`)、文位置の `config.X = v` を `Metadata` へ
(`rewrite_builtin_statement`, `parse.cpp:1988`)。binder が `Self` を実体化するのは
この規則の外。

**「裸/修飾の区別が消える」は印を残せば起きない。** `Self` は .bgn の構文に無く
この段以外では作られないので、`available(x)` は base が `Self`、`available(a.b.x)`
は base がそれ以外、で見分けられる。前例は `Cast` の `is_explicit`
(`<u8>(x)` と `u8(x)` は同じノードになるが、フラグで往復が守れている)。EBM が
区別を失ったのは実体化そのものではなく、印を持たずに実体化したから。

**利点 2 つ。** (1) rebase の差し替え点が明示になる — 綴る側で足していたときは、
式を辿って各 `Reference` の `Resolution` を引き field なら包み直す walk が要った。
(2) 判定が 1 箇所になる — 「解決先が Field なら前置」は綴る側の再導出で、実際
2026-08-31 に関数ローカルを取りこぼしている (`belong` で修正)。

**Ident は作り直さず持ち回す。** `Resolution` のキーは `Reference` ではなく中の
`Ident` で、`MemberAccess.member` も `Node<Ident>` なので、同じノードを移せば表は
無傷。これは飾りではない — 分岐の中で宣言された field と format 直下の
union field は同じ名前で別の宣言を指すので、持ち主から名前で引き直すと使用位置の
区別が消える。`typer` の `type_of_member_access` も base が `Self` のときは
`Resolution` を優先する。

**2 パスで書き換える。** arena の pool は `vector` なので、走査中に `make` すると
`data_at` で取った `NodeData*` が無効になる。差し替える参照を集める → ノードを
作る → スロットを差し替える、の順にして、走査中は確保しない。

**波及したのは 6 か所。** `unparse` (実体化した base は綴らない。綴ると `self` が
構文に無いぶん再 parse できないテキストになる) / `node/util.h` の `assign_root`
(実体化したレシーバは越えない — 越えると書き込み先が全部 self になる) と
新しい `referenced_name` / `requires` の `lhs_root_name` / `lowering/self_ref` の
`field_ref` (合成する参照も同じ形にする) / `available` の裸判定 / 既定の
`Reference` ハンドラ (レシーバの前置をやめ、`MemberAccess` + `Self` が綴る)。
`evaluator` と `endian_scope` は元から両方の形を見ていたので変更なし。

**測定** (`example/` 314 ファイル):

```
実体化                1989 参照
typed 22224 / 22244   (99.9%、未型付け 20 = 実体化前と同じ)
到達可能な式          20255 -> 22244   (差し替えごとに Self が 1 つ増える)
corpus                311 ok / 3 error
wire / unparse 往復    ともに ok
available -> 式 16 / 組めない 5        (実体化前と同じ)
```

**境界。** 実体化するのは receiver 1 段 (= その format のインスタンス) まで。
腕の経路まで実体化すると格納戦略をフロントエンドが決めることになる — EBM の
`self_ref` スタックがそれ。腕の経路は `UnionLayout` + バックエンドの選択。
`Self.owner` はその起点を指すだけで、そこから先は持たない。

### `self` を文法に足した (2026-09-01)

実体化と同じノードを**原文にも書けるようにした**。予約語に `self` を足し
(`src/core/lexer/lexer.h`)、parse が `Self{is_explicit: true}` を作る。
`owner` は parse が入れる — `current_member_` (field の belong) と並べて
`current_receiver_` を持ち、こちらは format / state でだけ更新する
(fn の body に入っても `self` は外側の format)。format の外に書いたら
その場でエラー。

**暗黙と明示で解決の仕方が違う。** 意図的:

| | 解決 | |
| --- | --- | --- |
| 暗黙 (`x` → `self.x`) | 名前解決が決めた先をそのまま | 分岐の中の field と format 直下の union field の区別が残る |
| 明示 (`self.x`) | 持ち主からメンバを引く | 同名の local に隠されない |

暗黙のほうは「裸の名前をどう綴るか」の話なので解決は既に済んでいる。明示のほうは
書いた側が「レシーバのメンバ」と言っているので、普通のメンバアクセスとして引く。
`typer` の近道は `!is_explicit` のときだけ通る。

**書けると効くのは 2 つ。** 同名の local に隠された field を指すこと
(`testdata/self_keyword.bgn` で確認: `self.len` は 2 か所とも `Field` に、
裸の `len` は `VariableDefinition` に解決される) と、インスタンスそのものを
渡すこと。`available(self.x)` は `available(x)` と同義で、判定は
「base が `Self`」のままなのでどちらも裸扱い。

**往復は `is_explicit` が守る。** `Cast` の `<u8>(x)` / `u8(x)` と同じ、
「同じノードに畳んだ 2 つの書き方」の区別。unparse は明示のものだけ綴る。

コーパスへの影響なし (`example/` で `self` は全部コメント中の
`self-describing` などで、識別子としては 1 件も使われていない)。ただし
**予約語は src2json と共有**なので、`self` を書いた `.bgn` は旧経路では
構文誤りになる。

### ビット群 (2026-11-07、`lowering/bit_group`)

nast2go が止まった理由の 1 位 (非オクテット整数 59) に当たるもの。EBM では
`merge_bit_field` で、CFG を使って経路ごとに畳む。

**CFG より先に、CFG の要らない場合を作った。** `nast_probe bits` で
example/ のビット群 (バイト境界に乗らない field の連続) を閉じ方で数えた:

```
群: 平ら (Body 内で閉じる)          350   68.9%
群: 閉じる前に分岐の腕などの終わり     75   14.8%
群: 閉じる前に分岐                   43    8.5%
群: 閉じる前に format の終わり       24    4.7%
群: 閉じる前に可変幅                 12    2.4%
群: 閉じる前に分岐以外の文            4    0.8%
群 合計                             508
```

分岐の 43 と腕の 75 は同じ現象を両側から数えている (quic_varint の
`prefix :u2` + `match prefix: 0 => value :u6 ...`)。経路を辿る必要があるのは
親の側で数えて 43 群前後。「平ら」は wirespec の BitGroup と同じ条件で、
これは CFG なしで 1 回の読み書きに畳める。format の終わりの 24 は経路ではなく
format の境界を跨ぐ話 (mptcp の `MpJoinSyn` は親の `subtype :u4` と合わせて
1 バイト) で、別に解く。

組み方は「群全体を 1 つの整数として読み、先頭の field を上位として切り出す」:

```
bits15 := (u16(buf[o]) << 8) | u16(buf[o + 1])
has_checksum = <u1>((bits15 >> 15) & 1)
...
version = <u3>(bits15 & 7)
```

書く側も `bits<id> := (… | …)` を 1 度組んでから `split_int` に渡す
(`split_int` は値の式をバイトごとに繰り返すため)。宣言は初期化子があるので
`Builder::define` で合成できる (値の無い宣言が書けない、の制約には当たらない)。

**順の決め方 (2026-11-07 同日に修正)。** 最初は「msb から、2 バイト以上は
big のときだけ」で組んでいたが、既存の挙動と食い違っていた。ebmgen の
`bit_manipulator` はバイト内の位置を `big ? 8 - n - off : off`、値への積み方を
`big ? size - done - n : done` で決めている — little なら群を LE の整数として
読み、先頭の field を下位に置く。**1 バイトの群でも同じ** なので、little の
1 バイトを msb から切っていたのは黙って違う値を出すバグだった。

ADR 0046 の言い方では、ebmgen は 3 軸 (byte / bit stream / bit mapping) を
1 つの Endian に潰していて、表現できるのは対角の 2 象限 (BE×MSB, LE×LSB)
だけ。nast はその対角を既定にし、`input.bit_order` のスコープを
`EndianScope` で追って FieldEndian (`bit_order` / `bit_order_dynamic`) に載せた:

- bit_order の指定が無い → バイト順に従う (big は msb、little は lsb)
- 1 バイトの群 → バイト順が効かないので bit_order だけで決まる
- 2 バイト以上の LSB の群 → バイト順が何でも、ビットの並びとして下から読む (リトルの整数)。
  群の中の field は隣と同じ byte を分け合うので、バイト順には従えない (ebmgen も同じ)。
  byte 境界から始まり byte 境界で終わる 2 バイト以上の field が群の中に来る時だけは、
  どちらの順か決まらないので断る
- 2 バイト以上の LE×MSB → 組めない。8 bit を超える field の意味が決まっていない
- bit_order が実行時に決まる → 組めない

平らな 350 群のうち組めたのは 338。残り 12 の理由 (`bit_group_refusal`):

| | | |
| --- | --- | --- |
| 整数と enum 以外の field | 3 | 入れ子 format |
| 2 バイト以上で非対角 | 3 | hci.bgn (LE×MSB) ×2、feature_test/bit_fields |
| バイト順の表に無い field | 2 | ttf.bgn の `flags :format Flags:` — field の型の位置に書いた inline format の body を EndianScope が辿っていない。しかもこれは `config.type = u16` 付きで、群の切り方も別に扱う必要がある |
| ビット順がバイト順に従い、そのバイト順が実行時に決まる | 2 | bpf.bgn。combine_int_either と同じく両方を組んで選ばせる形にできる |
| 符号つき | 1 | capnproto の `offset :i30` |
| 64 ビットを超える | 1 | |

### 分岐を跨ぐビット群 (2026-11-07、`bit_routes` / `routed_bit_group`)

「CFG が要る」と書いていた側。**作ったのは CFG ではなく木の上の経路の
数え上げ。** EBM の `search_byte_aligned_route` は CFG を BFS して群の先頭から
バイト境界で閉じるまでの経路を集めるが、nast の制御は構造化されている
(If / Match / Loop のみ、goto 無し) ので、Body と添字のフレームを積んで
木を辿れば同じものが出る:

- 分岐はそれぞれの腕へ分かれる。既定の腕 (else / `..`) が無ければ「何も
  読まずに分岐の後へ進む」経路も足す。ただし match が照合する値の取りうる値を
  定数と定数範囲の腕で全部覆っていれば (幅 16 ビットまで) 抜け道は無い —
  quic_varint の `match prefix: 0 => … 3 => …` がこれ
- 腕の終わりで開いていれば、フレームを降ろして分岐の後へ戻って続ける
- ループと幅の決まらない field に当たったら、その経路は閉じない
- 宣言 (fn / 入れ子の format / enum / state) は読み書きしないので通る
  (最初は fn に当たって止まっていた)。検査・定義・config・順の指定は、式が
  入出力に触れないとき (呼び出しが無く `input` / `output` も出てこない)
  だけ通る。`x := input.get()` を通すと読む順が入れ替わる。example/ では
  通していた中に触れるものは組めた群に無かった (338 / 12 は変わらず) が、
  mptcp の `optionLength ::= input.scope_length - 2` のように位置に依らない
  ものまで止めるので保守側
- return / break / continue は通らない。当たった経路は閉じない側に数え、
  群ごと断る (ループの中で break で抜ける経路はそこで群が開いたまま)

example/ の分岐を跨ぐ 43 群を経路で数えた:

```
全経路が閉じ、各 field の位置が経路によらず 1 つ   13
全経路が閉じるが、位置が経路で変わる                2
閉じない経路がある                                28
```

閉じない 28 の中身は主に 3 つ: 腕が入れ子 format (mptcp の `subtype :u4` +
`match subtype:` の腕が `MpJoinSyn` など — 「format の境界を跨ぐ」と同じ問題)、
バイト境界に戻らないビット列 (qr_code — very_slow の領分)、64 ビット超。

**位置が 1 つなら実行時のカーソルが要らない。** EBM の `multi_route_merged` は
最大長のバッファとビット位置の変数を持ち、field ごとに足りないバイトを
足し読みする。位置が静的なら、field を読む前に要るバイト
`[ceil(off/8), ceil(end/8))` も、書いた後に書き終わるバイト
`[floor(off/8), floor(end/8))` も静的に決まる (手前の field が必ず off まで
来ているので)。`routed_bit_group` は field ごとにその 2 つの範囲を返し、
`lower_routed_bit_decode/encode` は field が乗っている n バイトを 1 つの整数と
見て切り出す / 0 で埋めたバイトへ OR で重ねる。バイトを持って読み足すのは
呼ぶ側 (規約どおり):

```
--- prefix @0 :2  読む前に [0, 1)  書いた後に [0, 0)
prefix = <u2>((u8(buf[o]) >> 6) & 3)
--- value @2 :62  読む前に [1, 8)  書いた後に [0, 8)
value = <u62>((((u64(buf[o]) << 56) | … | u64(buf[o + 7])) & 4611686018427387903)
```

43 群中 12 が組めた (13 のうち 1 つは腕の field が入れ子 format)。位置が
経路で変わる 2 群は EBM と同じ実行時カーソルが要る。

### field と群の対応表 (2026-11-07、`bit_layout`)

バックエンドが field ごとに「平らな群の何番目か / 分岐を跨ぐ群の何番目か /
組めない (理由)」を引く表。format の Body を 1 回歩き、バイト境界にいる所で
バイト境界に乗らない field に当たったらそこから群を作る。群に入った field は
腕の中や分岐の後にあっても群の一員として載り、歩く側はもう触らない。

**群が閉じないと後ろの位置が分からない。** `bit_groups` は Body ごとに見て
いたので、閉じない群の後をバイト境界から始め直していた。表は「位置が
分からない」を Body の残りと囲む Body の残りへ持ち越し、その間の field は
バイト幅でも「手前の群が閉じない」で載せる。分岐を跨ぐ群が組めないときも
同じ。平らな群が組めないだけ (64 ビット超など) なら閉じてはいるので持ち越さない。

`bit_groups` で組めていた平らな群 338 のうち 4 が表では外れた。どちらも
以前の数え方が誤り:

- can の `if control.fdf == 1: stuff_count :u4` の後の `crc :u15` +
  `crc_delimiter :u1`。腕で 4 ビットずれるので crc はバイト境界に無い
- wimax の `wimax_mac_DLMAP_IE` の else の腕の 3 群。`diuc :u4` から始まる
  群が可変長の配列 (`CID :[N_CID]u16`) で閉じないので、腕の中の位置は
  4 ビットずれたまま

**閉じた後に群の field を読み直す経路。** 表を作っていて見つけた分岐を跨ぐ群の
穴。

```
prefix :u2
if prefix == 0:
    v :u6
tail :u6
```

経路は `prefix v` (8 で閉じる) と `prefix tail` (8 で閉じる) で、どの field も
位置は 1 つなので組めていた。ところが腕に入る経路は v で閉じた後に tail を
新しいバイトから読む。経路に閉じた後の続き (`BitRoute::rest`) を持たせ、
続きに群の field があれば断る。example/ の組めた 12 群は変わらなかった。

example/ (311 本) の表:

```
format: 群なし 1764 / 全部載る 260 / 組めない field あり 62
群:     平ら 334 / 分岐を跨ぐ 12
field:  平らな群 1226 / 分岐を跨ぐ群 57 / 組めない 363

組めない理由 (field 数)
  閉じない経路がある                    94
  閉じる前に Body が終わる              73  (format の境界を跨ぐ、腕で閉じない)
  手前の群が閉じない                    70
  手前の分岐を跨ぐ群が組めない          29
  閉じる前に読み書きする文              22
  整数と enum 以外の field              21
  64 ビットを超える                     15
  バイト順の表に無い field              13  (ttf の型の位置の inline format)
  閉じる前に幅の決まらない field        12
  2 バイト以上で対角でない               7
  ビット順が実行時かターゲットで決まる   5
  符号つき                               2
```

群を持つ format 322 のうち 260 はバックエンドが表を引くだけで全部組める。

### 断る理由の 2 種類 (2026-12-24、`bit_refusal_kind`)

群を断る文を、理由の種類で 2 つに分けた (`lowering::bit_refusal_message`。nast2go と codec.hpp の
Walker が使う):

- `bit group not expressible with byte-level IO: ...` — byte 単位の IO で表せない形。
  閉じる前に Body が終わる / 閉じる前に読み書きする文 / 閉じる前に幅の決まらない field /
  経路が byte に揃わない、とその後ろの「手前の群が閉じない」。ADR 0046 の bit 単位の
  参照意味論 (very_slow_bit_ops) の側に置くもので、この lowering では組まない
- `bit group not supported yet: ...` — それ以外 (64 ビット超、対角を外れる、実行時の
  bit 順、経路で位置が変わる、整数と enum 以外の field など)。lowering を足せば組める見込み

example/ と rebrgen/src/test の nast2go で、前者 43 行 / 後者 11 行。出力は文だけが変わった。

### 組めない群の調査 (2026-12-24、EBM main c8d6131a と比べた)

確認済み (nast2go と、ebmgen → ebm2go → go vet。値の往復は EBM 側では未実行):

| 形 | nast2go | EBM (main) | 区分 |
|---|---|---|---|
| 経路で field の bit 位置が変わる (routed_bits_merge) | 断る | 通る (実行時の offset) | R1 |
| 2 バイト以上で対角を外れる (little × msb など) | 断る | 通る | R2 |
| bit 順が native の byte 順に従う | 断る | 通る | R3 |
| 平らな群が 64 bit を超える | 断る | ebm2go が失敗 | R4 |
| 定数個の bit 配列 `[54]u1` | 断る | ebmgen が失敗 | R6 |
| 子の format が byte に揃わず、親の群の中で閉じる | 子も親も断る | vet が失敗 | F |
| format が byte に揃わずに終わる | 断る | 読み書きが not implemented | K |
| 一部の経路が揃わずに format が終わる | 断る | vet が失敗 | K |
| 群の途中で byte を読む (input.get) | 断る | ebm2go が失敗 | K |
| 可変個の bit 配列 `[n]u1` | 断る | not implemented | K |
| 揃わない位置の byte 配列 | 断る | vet が失敗 | R6 の延長 (対象外) |

- K は byte 単位の IO で表せないもので、断ったまま (上の「断る理由の 2 種類」の前者)。
  corpus で 31 宣言
- routed_bits_* の 7 入力のうち、nast2go は merge (R1) 以外の 6 つを出せる
- 増える見込み (nast2go、corpus): R1 +1 (complex_case HighEdge)、R2 +3 (hci HCICommand /
  ACLData、bit_fields LSBProiorLayout)、R3 +2 (bpf Instruction、test_cases NativeBitField)、
  R4 +1 (bit_fields BitFields)、R6 +1 (ipv6addr LinkLocalUnicast)、F +1 (3gpp LteMib)。
  最大 9。群を根にする連鎖は ac3 Ac3Syncframe ← Ac3Bsi (K) の 1 件だけ

案 (未実装。順は R1 → R4 → R3 → R6。R2 は意味の確定が先、F は着手しない):

- ~~R1~~ 実装済み (下)
- R2: 意味を ebmgen の transform/bit_fields.cpp に合わせる。象限の意味を nast で新しく
  決めるならユーザーの判断
- ~~R3~~ 実装済み (下)
- ~~R4~~ 実装済み (下)
- ~~R6~~ 実装済み (下)
- F: 子が平らな field だけなら親の群に展開する

### 経路で位置が変わる群 (R1、2026-12-24)

`sel :u4 / if sel == 0: a :u2 else: b :u10 / t :u2 / c :u8` の t は経路で 6 か 14 に
ある。位置の候補は経路の数え上げで静的に有限なので、routed_bit_group は (field, 位置) ごとに
1 つずつ載せて dynamic を立てる。読む前 / 書いた後のバイトの範囲は、経路の手前の field が
その位置まで読み (書き) 終えていることから、位置だけで決まる (今までの静的な形のまま)。

Walker は dynamic な群で、群の先頭に位置の変数 (`bitpos<id> := u64(0)`) を置き、field を
読み書きするたびに offset + bits を入れる。位置が 2 つ以上ある field は、その変数の値で
載せた位置のどれかを選ぶ分岐 (branch_arm / branch_end) にする。口は増やしていない。
EBM の multi_route_merged は群の中の位置そのものを実行時に持って切り出す。意味は同じで、
routed_bits_merge (main の 974d086c と同じ入力) が nast2go で通る。

- 試験: pipeline の RouteMerge (位置ごとの載り方)、unictest の routed_bits_merge と
  routed_bits_values (経路ごとの全 bit 1 / 全 0 / 交互、3 経路、列、途中で切れる入力)。
  加えて Go で RoutedBitsValues / Three の 3 バイトの全入力 (2^24) と complex_case の
  HighEdge の 2 バイトの全入力を、手で書いた参照と値・読んだ長さ・書き戻しで比べた
- NoElse (else の無い腕の後の field) は、腕に入る経路が閉じた後に pad を読み直すので、
  前と同じく断る (理由が「閉じた後に群の field を読み直す経路」に変わった)
- nast2go の corpus で増えたのは complex_case の HighEdge だけ

### 64 ビットを超える平らな群 (R4、2026-12-24)

閉じた平らな群が 64 ビットを超えるときは、1 つの整数に読まず、経路 1 本の分岐を跨ぐ群
(routed_bit_group) として組む。field ごとに載るバイトの範囲と shift を持つので、断るのは
1 つの field が 8 バイトを跨ぐときだけ (`a :u4 / b :u62` の b は 4..65 で 9 バイトに載る)。
経路の数え上げの 64 ビットの打ち切り (BitRoute::End::too_long) は外した。field ごとに
読むので経路の長さに上限は要らない。外しても corpus で新しく組める分岐を跨ぐ群は無かった。

- 試験: pipeline の Wide72 / WideSpan、unictest の wide_bits (`a :u12 / b :u60` の b が
  ちょうど 8 バイトに載る形を big / little で、15 field の 120 ビット。全 bit 1 / 0 / 交互 /
  field ごとに違う値 / 途中で切れる入力)。Go で各形の 20 万組の乱数の値を参照の pack と比べた
- nast2go の corpus で増えたのは feature_test/bit_fields の BitFields だけ

### bit 順が target / 実行時のバイト順に従う 1 バイトの群 (R3、2026-12-24)

`input.endian = config.endian.native` (または実行時に決まる順) で input.bit_order の無い
1 バイトの群は、bit 順がバイト順に従うので静的に決まらない。order_of は断らずに follow を
立て、lower_bit_group_decode / encode が lsb の形と msb の形を組んで
`if IsLittleEndian(order) { lsb } else { msb }` にする (order が null なら target の順)。
2 バイト以上はバイト順も決まらないので、前と同じく断る。分岐を跨ぐ群も断ったまま
(位置ごとの形の両方を組むのは未着手)。

- BitGroupShape::follows_byte_order: nast2go の flat_group (1 つの整数を読む native な形) は
  これが立てば lowering の文の形に落とす
- nast2go: lowering が組んだ If を stmt で綴る (fn の本体の if 連なりと同じ if_chain)。
  IsLittleEndian は target の順だけ `(binary.NativeEndian.Uint16([]byte{1, 0}) == 1)`、
  実行時の順は前と同じ文で断る
- 試験: pipeline の NativeOneByte / NativeTwoBytes、unictest の native_bits (往復のみ。
  どの bit を取るかは target で変わる)。Go で 2 バイトの全入力について、native の版が
  little の版と、条件を true / false に固定した版がそれぞれ little / big の版と同じ値を
  読み、書き戻すことを確かめた (この host で通らない腕も)
- nast2go の corpus で増えたのは bpf の Instruction と test_cases の NativeBitField

### config.type の format は 1 つの整数 (2026-12-25、ADR 0052)

直下に `config.type = uN` があり、整数と enum の field だけでできた format は、全体を 1 つの
平らな群 (`BitGroup::word`) にする。byte の順 (型の綴りか input.endian) で整数を 1 つ読み、
input.bit_order の順で bit を field に渡す。2 つの順は別々なので、LE×msb と BE×lsb も読める。
前は `config.type` を見ておらず、LE×msb の `c :u1 / b :u7 / a :u24` で c を先頭の byte から
取っていた (黙って違う値)。

- 順が実行時か target で決まる時は、群全体を `if IsLittleEndian(order)` の 2 つの形に分ける
  (1 バイトの群の follow と同じ道)。bit_order が無ければ bit の順も一緒に変わる
- 対象の範囲は ebmgen と同じ (`word_format`)。対象外 (分岐、配列、入れ子など) は field を
  1 つずつ読み、stderr に理由を出す。それで書かれた順に従えない物は断る
- 型が `ul32` のように順を綴っている時、その順は format の block の頭に置いた `input.endian` と
  同じに効く。整数を当てられない format も、field をその順で 1 つずつ読む。違う順を綴った field と、
  format の中の `input.endian` は、どちらの順か決まらないので断る
- ebmgen より狭い所: 実行時に決まる bit_order は断る
- 群の途中に置いた config.type の format は断る (ebmgen も error)
- 試験: values/format_config_type、width (encode の範囲検査。probe.bgn と同じ組)

### 末尾の `[..]T(v)` (2026-12-25、ADR 0055)

`content :[..]u8`、固定幅の field、`zeros :[..]T(v)` で終わる並びは、入力の末尾から v が続く
長さを先に数え、後ろに残す長さの変数 (`Walker::run_tails`) を作る。content は「後ろは固定幅」の
時と同じ道で、固定幅の数の代わりにその変数を使って読む。形を見つけるのは `trailing_repeat`、
数える code は言語の口の `scan_run`。reader は残りを全部読んで戻してから数える。

- encode は zeros の前の値が v で終わらないことを assert で確かめる (`trailing_border`)。前の
  field から作れない形 (入れ子、bit 群、幅か順の違う整数、名前の無い field) は断る
- content の要素が T より広く、要素の途中が v の並びに食い込む入力は読めない
- 試験: values/trailing_repeat、trailing_border_test (encode の検査)

### 固定幅の field の後ろにある文字列 (2026-12-27)

`data :[..]u8`、`fcs :u16`、`end :"\x7e"` の文字列は、終端ではなく長さの決まった field として
数える (`field_follow`)。data は、入力の残りから後ろの長さの合計 (ここでは 3) を引いた所まで。終端として
探すのは、配列のすぐ後ろの文字列だけ。文字列が合うかは、その field を読んだ時に調べる。

- data の中に文字列と同じ byte 列があっても良い。文字列の後に余りがあれば、合わずに失敗する
- 文字列の後ろに長さの決まらない物があれば、今までどおり断る
- ebmgen は同じ所で断る (`follow: fixed, constant`)
- 試験: values/text_after_tail

### 定数個の bit の配列 (R6、2026-12-25)

**2027-01-02 に広げた**: 群の中なら、要素は何 bit の整数や enum でも、定数個の配列でも、中が field だけの
format でもよい (`lead :u4 / a :[2]u16`、`[2][2]u6`、`[2]In`、format の中の `[2]u4`)。一番内側の要素ごとに 1 つの
材料になり、上限の 64 はその数で数える。書き先は `BitStep` (field と、その後の要素の番号) の列で持つ。byte 境界から
始まる配列は、一番内側の要素の幅が 8 bit の倍数でない時だけ群になる。個数が実行時に決まる `[n]u4` は断るまま。
以下は最初の形の説明。

`[N]uK` (N は定数、K < 8、要素は整数か enum) は、N 個の field が並んでいるのと同じに
組む。`BitGroup` の fields と targets では 1 つのままで、読み書きの材料 (`BitGroupMember` /
`RoutedBitField`) が要素ごとに 1 つになり、書き先が `arr[i]` になる。平らな群、64 ビットを
超える群、分岐を跨ぐ群 (位置が経路で変わるものも) の全部で使える。

- 全体がバイト境界に乗る配列 (`[64]u1`) も群として組む。前は「要素が固定のバイト幅を
  持たない」で断っていた
- 期待値 (`[4]u1(0)`) は要素ごとに比べる (field_io の配列と同じ)。配列全体との比較は断る
- 配列が長さを型に持たない言語は `Walker::prepare_bit_array` で、decode の前に入れ物を作り、
  encode の前に長さを確かめる (nast2ts)
- 展開は 64 要素まで (`max_bit_array_elements`)。超えたら理由つきで断る。出力が要素の数に
  比例するため。format 1 つ (`[N]uK` と、揃える field) の出力の行数の実測:

  | 配列 | nast2go | nast2ts |
  |---|---|---|
  | 無し (`:u8` 1 つ) | 72 | 157 |
  | `[6]u1` | 95 | 180 |
  | `[54]u1` | 195 | 230 |
  | `[64]u1` | 266 | 293 |
  | `[64]u7` | 1007 | 799 |
  | `[126]u1` (上限を入れる前) | 861 | 653 |
  | `[1024]u1` (上限を入れる前) | 6465 | 4127 |

  64 ビットまでの群は 1 つの整数から切り出すので 1 要素が 1 方向 1 行で済む。それより
  広い群は、encode が要素ごとに定義と OR の 2〜3 行になる
- 上限を超える数を loop で読み書きする形は未実装 (example/ と rebrgen/src/test には無い)
- 試験: pipeline の BitArray / BitArrayRouted / BitArrayTooLong、ctest の bit_values
  (参照実装との値の比較。1 bit だけ立てた入力を全 bit ぶん含む)、unictest の bit_array_*
- corpus で増えたのは ipv6addr の LinkLocalUnicast と UniqueLocalUnicast (nast2go と nast2ts)

### 範囲と複数の値の意味 (2026-12-26、EBM と揃えた)

- `a..b` は b を含まず、`a..=b` は含む。match の分岐、比較 (`==` / `!=`)、field の引数で同じ
- `x :u8(7, 128..=255)` は「どれかに一致」。`field_args` が match の `7, 128..=255 =>` と同じ
  OrCond に組み、比べる所 (`lower_range_compare`) が `||` に展開する
- 対象の無い match の `a == 1, b == 2 =>` も `||` に展開する
- 名前の無い field に範囲や複数の値を付けた形は、書く値が決まらないので断る (どの幅でも)
- 試験: ctest `nast2go_ranges` / `nast2ts_ranges` (1 byte の全部の値)、`nast2go_nested_fields`
  (入れ子の match の値と available)

### nast2go (2026-11-18 作り直し、`backends/go` + `backend/codec.hpp`)

§1 の初代は AST から直に codec を書いて止まった。2026-11-09 の 2 代目は
lowering の文の形を**無条件に**使い、ebm2go より劣化した出力を出した
(整数を手書きのシフト、1 バイトずつ読む、`[len]u8` を要素ループ、口は
`[]byte` だけ)。lowering の形は「言語が native な書き方を持たないときの既定」
であって、毎回使うものではなかった。

今の形:

- `backend/codec.hpp` の `Walker` (CRTP) が format の Body を言語に依らず歩く。
  bit_layout を引いて 1 つの値 / 配列 / 平らな群 / 分岐を跨ぐ群 / 入れ子 /
  分岐に振り分け、各口の既定は lowering の文の形。言語は native に書けるもの
  だけ上書きし、書けなければ `Walker::scalar(...)` で既定に落とす
- lowering はデータの形も返す: `scalar_shape` (幅・符号・バイト順)、
  `bit_group_shape` / `routed_span` (位置・shift・mask)。Go はこれを
  `binary.BigEndian.Uint16` / `AppendUint16` / 1 つの整数の shift と mask に綴る
- 本体は 1 つで、口ごとに展開する (slice / reader / append)。1 つの本体を
  口の分岐で共有すると、interface に渡すバッファがエスケープ解析でスライスの
  口までヒープに逃げる (udp で測定、`rebrgen/save/cmp/bench`)
- API は ebm2go と同じ (`DecodeSlice` / `Read` / `Append` / `EncodedSize` と
  `Decode` / `Encode` / `Write`)。unictest の Go のハーネスがそのまま使える
- 数えるだけの口 (2026-12-24): `EncodedSize()` の本体 `encodedSize(out int)
  (int, error)` は、encode の本体をもう 1 度、書く代わりにバイト数を足す形に
  展開したもの。`Walker::counting` を立てると、lowering の文の形からは検査だけを
  残し (`checks_of`)、バイト数を `count_bytes` に渡す。バッファを作らないので
  確保は無く、encode が断る値はここでも同じ error で断る

検証は unictest。`rebrgen/test/unictest_nast.json` (CI では `test/unictest.json` の
runner と並べて shard にする。ADR 0054) と `unictest_setup.py` の nast2 の分岐で、nast の実行ファイルに .bgn を
直に渡し、テストは ebm2go の `unictest.py` を使う:

```
cd rebrgen && ../tool/unictest.exe -c test/unictest_nast.json --save-tmp-dir --clean-tmp     --shorter-path --parallel-limit 4 --output-json save/nast_unictest.json
```

同じ入力 (test/inputs.json の 59 本) × 同じ 3 つの口での比較 (2026-11-18 夜):

```
           ebm2go    nast2go
std-io      55/59     52/59
slice-io    56/59     52/59
append-io   56/59     52/59
計         167/177   156/177
```

nast2go だけが通る: http2_frame_inline_test (3 つの口とも)、ipv6_invalid_test (std-io)。
ebm2go だけが通る: capnproto_test / generics_uses_foo / native_endian_test /
subrange_align_test / wasm_src2json。止まる理由:

| format | 要るもの |
| --- | --- |
| ~~capnproto~~ | 符号つきのビット群 (符号拡張)。2026-12-24 に対応、下記 |
| generics_basic | generics の実体化 (前段に段が無い) |
| ~~netlink / subrange_align~~ | `input.align` (絶対 offset = 実行時の位置が要る、ADR 0038)。2026-12-24 に対応、下記 |
| wasm | 普通の fn (メソッド `u32()` と、それを使った暗黙の変換)、腕ごとに型の違う field |
| ~~tar~~ / softether | 普通の fn の呼び出し (`oct2int` / `isUtf8`)。2026-12-24 に対応、下記。softether は腕ごとに型の違う field (`Element.value`) が残る |

ここまでに足したもの (この日の順):

- 文字列の期待値と、長さの無い配列の終わり方 (`lowering/follow`: 元実装の
  Follow / fixed_tail_size と同じ規則。nast の解析に無かった)
- `input = input.subrange(n)` (`lowering::subrange_length`、型付けが
  StreamType に載せた長さ) と、要素がバイトでない長さの無い配列
- `error(...)`、`sizeof`、`available`、import した module
- 手書きの `fn decode` / `fn encode` (`Walker::run_custom`)。input.get は文の
  前に出す、`xs[xs.length] = v` は末尾に足す、式だけの文は検査
- `input = input.map(f, g)` (websocket。以前は input.xor、ADR 0068)
- state 変数 (Requirements が伝播させた state を *Impl の引数で渡す。ebm2go の
  *_impl と同じ形) と format の途中の return

2026-12-24: ハーネスが `EncodedSize()` を必ず呼ぶようになり (bd08b200)、nast2go は
0/201 に落ちていた (180 は `EncodedSize` が無いためのコンパイルエラー、21 は format を
生成できていない)。数えるだけの口を足して 180/201 (67 本 × 3 つの口)。残る 21 は
capnproto / generics_uses_foo / native_endian (netlink) / subrange_align / tar /
softether / wasm の 7 本で、理由は上の表のとおり。example/ から生成できた 1736 format に
乱数の入力から組んだ値 (壊した値も含む) を渡し、`Append(nil)` と長さも error も
同じことを確かめた。合わなかったのは minecraft の `Varint` を使うものだけ: 手書きの
`fn encode` が自分の field を書き換えるので、何度目の encode かで結果が変わる
(`Append` を 2 度呼んでも同じことが起きる)。

続けて符号つきのビット群に対応し、capnproto の 3 件が通って 183/201 (残り 18 は
上の 6 本)。符号拡張は整数の合成 (`int_bytes`) と同じく lowering が持つ:
切り出した値を符号なしのまま `(part ^ S) - S` (S は符号ビット) にして型へ cast する。
引き算の桁借りが前提なので、桁借りをエラーにする言語は wrapping の演算で綴ること
(`lowering/bit_group.hpp` の冒頭)。下地が符号つきの enum はまだ断る。

さらに `input.align` に対応し、netlink と subrange_align の 6 件が通って 189/201
(残り 12 は generics_uses_foo / tar / softether / wasm)。位置の持ち方:

- 起点は公開の口を呼んだ時点で、subrange の中でも 0 に戻さない (ADR 0038)。
  `DecodeSlice` の off や `Append` の out に既に入っている分は数えない (ebm2go と同じ)
- slice は `base + *off`、append は `base + len(out)`、count は `out` で、どれも今ある
  値から出る。reader だけは読んだ量を `*pos` に足す。位置を数えない子を reader で
  読むときは `io.LimitedReader` を挟み、残りの減りから量を知る (子の形を変えない)
- 位置を引数で受けるのは align を自分か入れ子が使う format だけ (`Requirements` の
  `decode_offset` / `encode_offset`)。ほかの format の出力は変わらない
- field は `[単位-1]uint8` で、書くのは先頭の padding の分だけ (ebm2go と同じ)
- ebm2go との差: decode は field を先に 0 で埋める。値を使い回したときに、前に
  読んだ padding が後ろに残らないようにするため
- 閉じていないビット群の途中の align は断る (`bit_layout`)。分岐を跨ぐ群は閉じるまで
  書き出さないので、`len(out)` が実際の位置より手前になる

example/ 全体の `go vet` (`measure.py -j 4`) は 190 本が全 format を生成して
通過。落ちる 2 本は .bgn 側 (bpf の `magic != A || magic != B` は常に真、
feature_test/recurse_defs は定数の循環)。

続けて普通の fn (トップレベルの `fn`) の呼び出しに対応し、tar の 3 件が通って 192/201
(残り 9 は generics_uses_foo / softether / wasm)。nast2go での形:

- パッケージ直下の func。名前は .bgn の綴りのまま (トップレベルの定数と同じ。決める所は
  `fn_name` の 1 か所)。出すのは、出せた format から (fn 経由も含めて) 呼ばれる fn だけ。
  呼ばれない fn は組めなくても黙って外し、組めない fn を呼ぶ format はその理由つきで落とす
- 対象は読み書きの無い fn: input / output / state を触るもの、format を引数・戻り値に取る
  ものは断る。呼び出しは式のまま綴り、4 つの口で同じ。失敗しうる fn は `target_api.md`
- fn の中の式だけの文 (と assert) は、bool を返す fn では偽なら false を返す (ADR 0033)。
  それ以外の fn では失敗 (ADR 0057)。Go の規則で return に届かない本体 (値を返す
  match の式で終わる fn など) も断る
- 固定長の配列をスライスとして渡す (`<[]u8>(size)`) は `t.Size[:]` (ebm2go の
  `[]uint8(t.Size)` はコンパイルできない)。`for x in xs:` は `range`
- 生成できるようになった format: TarFile / UniStr / CpioNewcEntry / OggPage。example/ と
  rebrgen/src/test の 356 file で変更前と出力を比べ、既に生成できていた宣言は 1 行も
  変わらないことを確かめた (変わったのは 11 file で、消えた行は skip の注記だけ)

format のメソッドと、format の値を整数として読む所 (暗黙の変換の段階 1):

- format の中の fn (手書きの encode / decode を除く) は `func (t *Fmt) name()`。条件は
  トップレベルの fn と同じで、自分の field に代入するものも断る。名前は `method_name`
  (fn_name に加えて、生成する口と field の Go の名前を避ける)
- 配列の長さが format の値 (`data :[length]u8`、length :VarInt) なら、その format の
  cast method (元の is_cast) を呼ぶ (`length.u64()`)。拾うのは lowering/implicit_int、
  結果は LoweredImplicitInt 表。候補が 2 つ以上で決まらなければ断る。`input.subrange(length, at)`
  の長さと位置も同じ
- 整数との比較 (`length != 3`) は拾わずに断る。元の front end が型の誤りとして拒否する形
- 未決: nast の typer は format と整数の比較を拒否しない (元の typing は拒否する)。
  typer でも拒否するか
- 整数か enum への明示の変換 (`u64(len)`、`E(len)`) も同じ cast method を呼んでから
  変換する (`uint8(t.Flags.u64())`)。ebmgen の add_cast_func と同じ意味で、違いは候補が
  2 つ以上で決まらない時に断ることだけ。cast method の無い format は断る
- 整数の要る所に来た format の値は、配列と subrange の長さ、subrange の位置、明示の変換以外は全部断る。元の front end
  が受け付ける形も拒否する形も同じに扱う (黙ってコンパイルできない Go を出さない)。
  確認は testdata/format_value.bgn と backends/go/refuse_test.cmake (ctest の
  nast2go_refuse_format_value)

  | 形 | 例 | 断る文 | src2json |
  |---|---|---|---|
  | 演算 / 比較 | `len + 1`、`len != 3` | `op` between a value of format F and an integer | `+` は通す、`&` と比較は拒否 |
  | fn の引数 | `take(len)` | argument N of f is a value of format F | 拒否 (type mismatch) |
  | 戻り値 | `return len` (u64 を返す fn) | return of a value of format F from a fn that returns T | 通す |
  | 代入 | `x = len` (x :u64) | assignment of a value of format F to a variable of another type | 拒否 |
  | 添字 | `tbl[len]` | index by a value of format F | 通す |

  同じ format への変換 (`Chunk(c)`) と、format 型の引数 (その fn は別の理由で断る) は
  対象外。example/ と rebrgen/src/test の 356 file で出力が変わったのは quic_frame の
  StreamFrame / DatagramFrame の skip の理由だけ (`u8(hdr.type)`、hdr.type :VarInt。
  前から別の理由で断っていた)

暗黙の変換の段階 C (上の表の所でも cast method を呼ぶ) は調査済み・未着手:

- 確かめたこと
  - 元の front end: cast method の条件は ast/parse.cpp:1567-1591 の is_cast (引数 0、
    名前が整数型、戻り値が同じ符号と幅)。二項演算の型合わせは ast/tool/compare.h の
    common_type (:162、struct の cast_fns は :195-218 で、宣言順に最初に共通の型になる
    候補)
  - ebmgen: add_cast_func.cpp は戻り値の型がちょうど合う候補、無ければ最後の整数の
    候補。変換を入れる所は convert/expression.cpp の get_cast_type (STRUCT→INT は
    FUNCTION_CAST) と、二項演算 (:454-462)、return (statement.cpp:353)、配列の長さ
    (decode.cpp:401 / encode.cpp:266)、変数の初期値 (statement.cpp:1413)
  - ebm2go の go vet: 明示の変換 / 演算 / 戻り値は通り、添字と enum への変換は落ちる
  - corpus で段階 C が増やす宣言は 0。enum への変換が根の skip は 4 (http3 FrameBody、
    quic_frame AckFrame / ConnectionCloseFrame / AckMPFrame)。cast method の無い
    format を長さに使うものは 3 (avro String / Bytes、tls_record TransportParameter)
  - corpus に cast method を 2 つ以上持つ format は無い
- 案 (未検証)
  - lowering/implicit_int を、欲しい型を受け取る今の口のまま、変換 / 演算 / 戻り値 /
    代入の所からも呼ぶ。表は今の LoweredImplicitInt のままで足りる見込み
  - 欲しい型は typer が決める。演算は common_type と同じ規則にするため、typer が
    format と整数の組を受け付け、その結果の型を残す変更が要る (bind/typer)
  - 添字は、元の front end と ebm2go の扱いが揃っていないので断った
    まま (ユーザーに渡す論点)

### nast2ts (2026-12-24 開始、`backends/ts`)

2 つ目の言語。Walker (`backend/codec.hpp`) をそのまま使い、本体を read / write / count の
3 つに展開する (`decodeX` / `encodeXInto` / `encodedSizeX` の本体)。Go の reader の口
(ストリーム) は TS の API に無いので展開しない。入れ子は本体 (`readX(r)`) を直に呼ぶ。

整数は ebm2ts と同じ意味にした (number / `--use-bigint`)。nast2ts で足したのは、
number で持つ 33〜64 ビットの `+ - *` を number のまま計算し、`safeInt` で「正確な整数で、
符号なしなら 0 以上」を確かめる形。lowering が添字や長さを u64 で組むので、全部を bigint に
すると読み書きの度に BigInt が出る。number の演算の結果が正確な範囲にあれば 64 ビットの
演算と同じ値で、外れたら正しい値が number で表せないか桁あふれで回ったかのどちらかなので throw する。
ビット演算とシフトは ebm2ts と同じく bigint で計算して最後に戻す。

計算する幅 (2027-01-02)。u4 や u24 の途中の値は型の幅で切らず、nast2go が使う Go の整数と同じ
8 / 16 / 32 / 64 ビットで計算する。前は `u8(x * 4)` を 4 ビットで切っていて、x が 5 なら 4 になり
(nast2go と ebm2ts は 20)、example/tcp_segment.bgn の TCP が読めなかった。変数、引数、戻り値も
計算した値をそのまま持つ。`!x` と `-x` は nast2go と同じく型の幅で回す。入れ物の幅も超えた
ときは nast2go と同じくそこで回る (ebm2ts は回さない。全体の決まりは未定)。
検査は `test/compute_width_test.py`。

number の既定では、2^53 を超える整数は `RangeError` になる。unictest の set `typescript` では
34 入力 (18 source) がこれで失敗し、`typescript-bigint` では全て通る。ebm2ts の `typescript` と
`javascript` も同じ 34 入力が `UNSUPPORTED` で失敗する。分かっている失敗として赤のまま残す。

括弧は `backend/precedence.hpp` に JS の表 (`JsPrec`) を渡して決める。Go と違い .bgn の
木から下へ Need を渡すのではなく、綴った値 (`Val`) が一番外側の演算子を持ち、置く側が
`place(v, need)` で包むかを決める。number / bigint の変換 (`Number(..)`、`norm` の `>>> 0`
など) で綴りが原子に変わるため。外側の演算子が分からない綴りは、名前・数・メンバ参照・
添字・呼び出し・括弧で閉じたもの以外を包む (前の規則)。`& ^ |` と比較を混ぜる所、
異なるビット演算どうしは強さで足りても包む。`**` と `??` は綴らない。単項の被演算子は
単項でも包む (`- -x` が `--x` になる)。.bgn の Paren は置き場所の判定に任せて捨てる。

最初の段 (分岐の中の field を持たない format) の unictest (67 本 × typescript /
typescript-bigint): 33/134。落ちる 101 のうち 100 は生成できない format (union 未実装 /
state / input.align)、1 は number の leb128 で 2^56-1 が number で表せない (設計どおり)。

続けて input.align / state / input.xor を足して 35/134 (subrange_align が通る)。位置は
Reader / Writer の `off - start` で、start は公開の関数を呼んだ時点の off (subrange の子にも
引き継ぐ)。Go と違い、位置を引数で渡す形 (`Requirements` の `decode_offset`) は要らない。
state は本体の引数で受け、公開の関数が `newState()` (member を 0 / false / 空で埋めたもの。format の member だけは作れないので undefined) を作って渡す。
example/ と rebrgen/src/test/ の 352 本はどれも出力を出し、node で読み込めないのは
feature_test/recurse_defs (定数の循環、.bgn 側) だけ。型の検査 (tsc) はこの環境に無い。

実行時に決まるバイト順 (2026-12-24)。`input.endian = ...` の位置 (Walker の `directive()`)
で `lowering::lower_endian_variable` の `endian<id>` を `const endian<id> = <little なら true>`
として置き、その指定が効く field は `DataView` の little 引数にこの変数を渡す。値は
`config.endian.big / little / native` とその三項、bool の値 (omg_cdr の
`input.endian = endian.is_little_endian`。true が little) を受ける。
変数は指定の書かれた block に置くので、届く範囲は bind の「endian のスコープ」と同じ
(腕の中の指定は腕の外の field に効かない、入れ子の format に引き継がない)。
example/bpf.bgn の BPFHeader は `config.endian = ...` と書いていて、これは parse で
Metadata になり誰も解釈しない。そのため header の field は既定の big で読まれる
(.bgn 側。`input.endian` の誤りと思われる)。

fn の判定のうち言語に依らないもの (呼べる fn か、断る条件、どの道でも return で終わるか、
fn encode が自分の field に代入するか) は `backend/function.hpp` に置いた (2026-12-24)。
文面は nast2go と同じ。nast2go も cb431bad からこれを使う。
fn encode の判定で、nast2ts でも avro の Int / Long、llvm_ir の VBR、thrift_compact_protocol の
Struct を断るようになった (encodedSizeX が値を書き換えていた)。

bit 順が target のバイト順に従う 1 バイトの群 (R3、2026-12-25)。nast2go と同じく lowering の
文の形に落とし、`if (nativeLittle)` で両方の形を綴る。gen/nast-ts と gen/nast-bit-groups を
merge した直後は `follows_byte_order` を見ておらず、黙って msb の形だけを出していた
(読む側と書く側が同じだけ誤るので往復の試験は通る)。同じ形に付いた期待値の検査が、数える
だけの口 (`EncodedSize`) で落ちていたのも直した (`Walker::checks_of` が If の腕に入る)。
ctest の nast2go_bit_values / nast2ts_bit_values (`test/bit_values_test.py`) が、生成した code の
読む値を参照実装と比べる。

普通の fn の呼び出し (2026-12-24)。意味は nast2go と同じ: モジュール直下の `function`
(export しない)、出せた format から (fn 経由も含めて) 呼ばれる fn だけを出し、呼ばれない
fn は組めなくても黙って外す。組めない fn を呼ぶ format は理由つきで落とす。fn の中の式だけの
文 / assert は偽なら戻り値の型の既定値 (`default_value`。enum は `0 as number as E`) を返す。
`for x in xs` は `for (const x of xs)`、`for i in n` は `for (let i = 0; i < n; i++)`。
名前は .bgn の綴りのままで、`fn_name` の 1 か所で JS の組み込み、prelude の補助、生成する
関数 (`readX` / `decodeX` / `newX` などの接頭辞 + 大文字)、enum の値と同じ名前に `_` を付ける。
配列 / format への変換は TS で同じ型になるもの (`<[]u8>(固定長の u8 配列)`) だけ値をそのまま通す。
number の fn の中でも演算は safeInt を通るので、正確でない値は RangeError で止まる (失敗しない
fn という前提の例外。number の設計どおり)。

点検: `python src/core/nast/backends/ts/audit.py [--compare-go]` が corpus を nast2ts (number /
bigint) と nast2go で生成し、.bgn に書かれた値 (assert の原文・リテラルの field・固定長・定数・
enum) と綴られた値の照合、skip の理由の集計 (根と連鎖。`--compare-go` で nast2go も出せない
宣言を除く) を出す。トップレベルの定数が `=== 0` に化けていた誤りは、これで修正前の出力から
39 件拾える。

`Enum(x)` (typer が呼び出しの型を enum にした Call) は Cast と同じ変換として綴る (nast2go の
67fce6f5 と同じ。値の範囲は確かめない)。

format のメソッドと暗黙の変換の段階 1 (2026-12-24、gen/nast-go-methods の後)。意味は nast2go と
同じ (backend/function.hpp の method_owner / callee_method / check_method):

- メソッドは export しないモジュール直下の `function X_name(v: X, ...)` (案 A)。`x.m()` は
  `X_m(x)`、format の中の裸の `m()` はその format の値 (v か、WithReceiver のレシーバ)。
  呼ばれたものだけを出す。名前はトップレベルの fn と型の名前とぶつかれば `_` を足す
  (`fn Leb_u64()` があれば `Leb_u64_`)。メソッドどうし (format `X_a` の `b` と format `X` の
  `a_b`) は、ノードの順で先のものが名前を取り、後のものに `_` を足す
- 配列の長さに来た format の値は LoweredImplicitInt の呼び出し (`Leb_u64(v.len)`) にする。
  整数との演算 / 比較、fn の引数、戻り値、代入、添字に来た
  format の値は nast2go と同じ文で断る (型の名前だけが TS の綴り: `to number`)。確認は
  ctest の nast2ts_refuse_format_value
- corpus: skip 727 → 713。生成できるようになったのは asn1 の Len、id3v2 の ID3v2Frame、
  smf の MetaEvent / SysExEvent、wasm の ResultType / FunctionType / WasmName / WasmSection
  など。http3 / quic などは理由の根が union (VarInt) に移っただけ

群の中の format と、byte に揃わない format (2026-12-25)。群の中の format (`flags :Flags`) は、
中の field を群の field として読み書きする。中が field だけの format に限る。全体が byte に
揃わない format は、型だけを出して、encode / decode の関数を出さない (`2 bits wide, so it
cannot be read or written on its own` を注記と stderr に残す)。test の中の `Flags.decode(..)` は
同じ文で、場所つきで断る。型の位置に書いた名前の無い format の型の名前は
「外の format 名 _ field 名」(`Outer_flags`)。

## 5. EBM との差 (訂正を含む)

「置く側が違う」と書きかけたが誤り。EBM も emit 時にホイストしている:

```cpp
// default_codegen_visitor/visitor/Expression_CONDITIONAL_STATEMENT_class.hpp
MAYBE(w, ctx.get_writer());          // 文レベルの writer を貰う
w.get().write(target_str.to_writer());       // 宣言
w.get().write(conditional_str.to_writer());  // if
return ctx.identifier(ctx.target_stmt);      // 式の位置には名前だけ
```

実際の差は 2 つ:

1. **いつ作るか**。ebmgen は消費者を知らないので全部の三項に文形式を作る
   (`convert/expression.cpp` の `make_conditional`)。nast は要る言語が
   呼んだときだけ作る。置くのはどちらも emit 側
2. **宣言を合成できるか**。上記の通り

nast に無い部品: **`WriterManager` に当たるもの**。`node/code_writer.h` にあるのは
`IndentStackOf` までで、「今の文の書き出し先」を辿る仕組みが無い。三項の文形式を
実際に使うバックエンドが出た時点で要る。

## 6. 次

- ~~**CFG**~~ 木の上の経路の数え上げで済んだ (上の「分岐を跨ぐビット群」)。
  対応表もできた (上の「field と群の対応表」)。残りは位置が経路で変わる
  2 群 (実行時カーソル)、format の境界を跨ぐ群
- nast2go: unictest の残り 19 format を、上の「nast2go」の止まる理由の順に通す
- **union 越しのメンバアクセス** (`payload.payload`)。載せ替えは `WithReceiver`
  で済んだので、残るのはメンバアクセスを候補に分配する側
- `x.is_defined` は落とせるようになった (`lowering/enum_defined`、メンバとの
  比較の連鎖)。並びが連続していれば範囲比較に畳めるが、native に書ける言語が
  あるので綴る側の判断
- 畳み込み構文 (`sum(items, ...)` 相当) を言語に足すかどうか。`available` /
  `sizeof` と同じ「値に対する述語で意味は lowering 側」の系列だが、束縛の構文が
  無いので言語設計の判断が要る
- 残り: 式なし 14 / unknown 387

## 検証方法についての観察

今日見つかった実バグ 4 件 — `24 * ..` (範囲を長さとして掛けた)、括弧落ち
(`8 * len - 8`)、`1 ? 8 : ...` (match のパターンを条件にした)、field の二重計上
(binder が分岐に 2 種類の field を作る) — は**全部 unparse で `.bgn` として
印字して見つかった**。木を読んで論じるより、綴りに戻して眺めるほうが速い。

`nast_probe` (`tool/probe/`) がその用途の道具。入り口は 1 つで、見たいものを
最初の引数で選ぶ。ファイルが 1 つなら明細、2 つ以上なら集計。ソースはモードごとに
`size.cpp` / `endian.cpp` / `lower.cpp` に分けてある — 覚える名前は増やさずに、
木を見て何が見られるか分かるように。

```sh
python src/core/nast/build.py -r probe size   src/core/nast/testdata/nested_size.bgn
python src/core/nast/build.py -r probe endian example/bpf.bgn
python src/core/nast/build.py -r probe lower  src/core/nast/testdata/match_patterns.bgn
python src/core/nast/build.py -r probe size   example/*.bgn      # 集計
```

`-r <名前>` は `nast_<名前>` を建ててから走らせて、以降の引数をそのまま渡す。
ビルドツリーの場所を知らずに済ませるためのもので、他の道具にも使える
(`-r corpus --tree <f>.bgn` / `-r dump <f>.bgn`)。

id が分かっているものを 1 つずつ追うときは `nast_query`。ebmgen の interactive
debugger に当たるもので、`p <id>` がノードとその下の side table を一緒に出し、
`u` で綴りに、`src` で原文の位置に戻せる。**中身は `query/session.{hpp,cpp}` に
あって `nast_core` に入っている** ので、バックエンドや LSP からも同じ問い合わせ
ができる (`tool/query.cpp` は引数を読むだけ)。出力は文字列に積むだけで、
どこへ出すかは呼ぶ側が決める。
`find <Kind> [{ 条件 }]` で種別から探し、`show <Kind>` でそのノードの
フィールド名と型 (列挙は取りうる値も)、`lower <id>` でそのノードに当てはまる
lowering 規則を当てた結果が見られる:

```sh
python src/core/nast/build.py -r query example/dns.bgn -c "find Available"
#165    Available            @46:16  available(labels[i].pointer)
#222    Available            @52:16  available(lab.pointer)
```

確認用の `.bgn` は `src/core/nast/testdata/` にある。目で見るために書いたもの
だが、見た後は wire / unparse の往復に乗せて守る側に置いてある
(CMakeLists の `NAST_CORPUS` が example/ と一緒に拾う)。
