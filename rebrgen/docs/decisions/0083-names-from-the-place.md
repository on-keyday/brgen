# .bgn が名前を付けない型は、format と場所から名前を付ける

## 日付

2027-01-02

## 状態

採用 (最初の版)。

## 判断

1. union の case、union / variant の型 (bit group の中の物も)、名前の無い format (`inline :format:`) は、EBM の id (`tmp144`
   `Variant20` `Struct506`) ではなく、外側の format と場所から名前を付ける:
   `<Format>_<field の道>_<値 | else | case<k> | a_b (範囲 a..b) | a_up | to_b | a_or_b>`。入れ子の case は `_` でつなぐ。
2. RuntimeState は、その .bgn に最初に書かれた format の名前 + `RuntimeState`。.bgn に format が無い時は、
   最初の import の最初の format。
3. union を持つ field (holder) の名前は変えない。
4. 名前は 1 つの file の中で、大文字小文字を区別せずに一意にする。重なる時は後の方に `_2` `_3` … を付ける。
5. 値が 24 文字を超える時は、値の代わりに `case<k>` (何番目の腕か) を使う。
6. 層を `_` でつないで 1 つの名前にする言語 (TypeScript、Scala) は、場所の名前の上に holder の format 名を足さない
   (場所の名前が既に format 名で始まるため)。
7. Nim は型の場所の名前の前に `Bgn` を付ける (`BgnECHClientHello_type`)。Nim は最初の文字の後の大文字小文字と `_` を
   区別しないので、`ECHClientHello_type` は .bgn の enum `ECHClientHelloType` と同じ名前になる。Nim で同じ名前になる
   2 つの場所は、後の方に `_2` `_3` … を付ける (`BgnMap_header_size_value_case1_2`)。

## 動機

- **write once generate any language code**: id は .bgn の別の所を編集するだけで変わる。
  2 つの .bgn から生成した file を 1 つの program で使うと、同じ id の名前が重なった
  (test/two_formats の same_ids)。場所の名前は .bgn の他の所の編集では変わらない。
- **easy to write and read**: 利用者が case の型を書く時、`PubSubRequest_kind_JOIN` は .bgn から分かるが、
  `tmp144` は生成した code を読まないと分からない。

## 具体例

| .bgn | 前 | 後 |
| --- | --- | --- |
| `match kind:` の `Kind.JOIN =>` (format PubSubRequest) | `tmp144` / `Struct144` | `PubSubRequest_kind_JOIN` |
| `if fhd.fcs_flag == 0:` の腕 | `Struct383` | `ZstdFrameHeader_fhd_fcs_flag_0` |
| `0x02..=0x7f =>` | `tmp544` | `SnappyChunk_header_chunk_type_2_127` |
| `inline :format:` (format X) | `tmp54` | `X_inline` |
| RuntimeState (example/elf.bgn、最初の format が ELFFileHeader) | `RuntimeState` | `ELFFileHeaderRuntimeState` |

言語ごとの変わる名前の一覧と数は、引き渡しの時に save/names/ に置いた (各言語 2000 件前後)。

## 番号が動く時

`_2` `_3` の番号は、同じ元の名前 (同じ format の同じ field、または同じ format の式だけの条件) の中で、
.bgn に出て来る順に付く。別の format や別の field の編集では動かない。
同じ format の同じ field を条件の先頭に持つ `if` を、前に足すか消すと動く
(`if a == b:` `if a != b:` が `A_a_case1` `A_a_case1_2` の時、先頭に `if a < b:` を足すと番号がずれる)。
`case<k>` の k も同じで、同じ match / if の連なりの腕を前に足すと動く。

## これは X を意味しない

- holder の field の名前 (`tmp141` のような union を持つ field) は変えない (判断 3)。bit group を入れる field も今回は変えない。
- 局所変数の名前 (`tmp1323`) は生成した関数の中だけの名前で、この判断の外。
- 名前の長さに上限は付けない。長い名前は許す。

## 代替案

- case に番号だけを付ける (`Variant_1`): 腕を足すと全部ずれる。値や範囲から名前を付ける方が動かない。
- 一意にするために file の hash を付ける: 読めない。
