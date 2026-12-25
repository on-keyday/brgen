# format の config.type は 1 つの整数として読み、bit_order で field に分ける

## 日付

2026-12-25 (ADR 0046 の補足)

## 判断

format の直下に `config.type = uN` があり、その format が固定幅の整数 field だけで
できているとき、ebmgen は format 全体を 1 つの uN として読み、field に bit を
割り当てる。

- byte の順は、その場で有効な `input.endian` (実行時に決まるものも含む) か、
  型自身の endian (`ul32` など) に従う。
- bit の割り当ては `input.bit_order` に従う。lsb なら先頭の field が最下位、msb なら
  最上位になる。bit_order が無いときは今までどおり endian に従う (big は上から、
  little は下から)。
- EBM には普通の文として下ろす。整数を 1 つ読み、shift と mask で各 field に入れる。
  encode はその逆である。バックエンドは変えない。field の名前と型も変えない。

## 動機

- **enough to represent formats**: レジスタ表や BTF の `info` のように、little endian
  の 32 bit 語を上位 bit から書いた仕様がある。今の bit group は bit_order があると
  endian をそれで置き換えるので、LE×msb と BE×lsb を表せなかった
  (ADR 0046 の背景にある「1 軸に潰れる」問題)。config.type は「この format は 1 語で
  ある」と書き手が言っているので、byte の順と bit の順を別々に扱える。
- **write once generate any language code**: shift と mask と整数 IO だけで表すので、
  すべての ebm2* がそのまま対応する。

## 具体例

```
format BTFInfoMsb:
    config.type = u32
    input.endian = endian.is_big ? config.endian.big : config.endian.little
    input.bit_order = config.bit_order.msb
    kind_flag :u1
    kind :BTFKind   # u7
    vlen :u24
```

LE の `03 00 00 84` も BE の `84 00 00 03` も、u32 0x84000003 として読み、
vlen=3, kind=4, kind_flag=1 になる。書き戻すと同じ bytes になる。
`src/test/format_config_type.bgn` に 4 象限と実行時 endian の例がある。

`example/gpio_r1.bgn` は `ul32` のレジスタを bit 31 から順に書いているので
`input.bit_order = config.bit_order.msb` を足した。

## 対象と error

- 対象: field がすべて固定幅の整数 (またはそれを基にした enum) で、ほかには
  SpecifyOrder、metadata、assert、state 変数しか無い format。field の値の指定
  (`reserved :u2(0)`) は読んだ後に assert として確かめる。
- 対象外 (if、match、可変長、64 bit を超える型など) の format は今までどおり field を
  1 つずつ読み、理由を 1 行の warning で出す。例: `example/brgen_help/ssa.bgn` の
  VarInt、`example/feature_test/inline_format.bgn` の Item。
- 対象外で、しかも endian と bit_order の組が今の経路で正しく読めない物
  (LE×msb、BE×lsb、実行時 endian と固定 bit_order の組) は生成の error にする。
  黙って違う bit を読ませないためである。
- 対象外の format でも、型が `ul32` / `ub32` のように byte の順を綴っているときは、
  field をその順で 1 つずつ読む (format の block の中だけ。抜けると元の順に戻る)。
  warning にも「little endian で読む」と書く。以前は綴った順を使わず、その場の順
  (既定は big) で読んでいた。`ul32` で `00 01 ..` の u16 が 1 になっていた。
- 対象の format の field が自分の byte の順を綴っていて (`a :ul16` など)、それが
  整数の順と違うときは生成の error にする。field は整数の bit の範囲であり、自分の
  byte の順を持たないので、意味が決まらない。以前は黙って無視していた
  (`config.type = u32` の中の `a :ul16` が `01 02` で 258)。書き換え方は、field を
  `u16` と書くか、config.type を外して field ごとの順で読むか。整数と同じ順を綴った
  field と、8 bit 以下の field は通す。
- 型が順を綴っている対象外の format で、それと違う順の field があるとき、または
  format の中に `input.endian = ...` があるとき (型が順を綴っていれば対象の format でも)
  は、どちらの順で読むかが決まらないので生成の error にする。error には理由と
  書き換え方 (field の順を外す、input.endian を外す、型を `u32` にして input.endian に
  任せる) を書く。
- 対象の format で field の幅の合計が uN の幅と違うときも error にする。
- encode は、各 field の値が field の幅に収まるかを、整数を組み立てて書く前に
  すべて確かめる (ENCODE_INT_RANGE、ADR 0051)。収まらない値は encode の失敗になる。
  組み立ての `& mask` は残るが、値を黙って切るためのものではない。
- byte 境界に揃わない bit group の中に config.type の format を置くと、
  `collect_packed_fields` が断る (error)。これは前からの動作である。

## これは X を意味しない

- config.type の無い format の読み方は変わらない。今までの bit group と
  `packed_shift` の規則 (ADR 0046 の 7) はそのまま残る。
- field の引数の config.type (`x :u8(config.type = u16)`) はこの判断に含まない。
  今も「未対応」の warning のままである。
- ADR 0046 の very_slow 版の 3 軸の意味を決めるものではない。config.type の format は
  byte 境界に揃った 1 つの整数の IO になるので、very_slow 版でも byte の IO として
  扱われる (実行時 endian のときは byte 版の形が残る旨の既存の warning が出る)。

## 代替案

- 対象の format の中で順を綴った field を、その field の順で読み替える (整数の中の
  16 bit を byte を入れ替えて取る): 1 語として読むという宣言と食い違い、bit_order との
  組み合わせで意味が決まらない。error にして書き手に選ばせる。nast も断っている。

- bit group の規則そのものを変え、endian と bit_order を分ける: config.type の無い
  format の出力が全部変わり、既存の lsb の format (deflate、xz) の確認からやり直しに
  なる。書き手が 1 語と宣言した所だけに絞った。
- バックエンドに bit field 構文 (C の bit field など) を使わせる: 言語ごとに bit の
  並びが違い、多言語生成の目標に合わない。
