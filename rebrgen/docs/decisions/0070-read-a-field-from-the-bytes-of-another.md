# field を、前の field の byte 列から読む (`input = data`)

## 日付

2026-12-29

## 状態

決定 (2026-12-29)。const / `&self` は M1、逆の分からない byte 列は G1。G3 (新しい構文) は決めていない。
文中の「確かめた」は実際に動かした事、「推測」は動かしていない事。

## 判断

```
format A:
    n :u8
    data :[n]u8
    x :T(input = data)
```

- decode: `data` を読んだ後、x を `data` の byte 列を新しい入力として読む。先頭から読む。今の入力の位置は動かない。
  読み終えて byte が余れば失敗 (ADR 0060 の subrange と同じ)。足りなければ decode の失敗。
- encode: x から byte 列を作り直して `data` に入れ、`data` の長さを持つ field (n) もその長さにしてから、n、`data` の順に書く。
  x の位置では何も書かない。利用者が `data` と n に入れた値は使われない。
- 書けるのは、同じ format の前にある `[n]u8` または `[..]u8` の field の名前をそのまま書く形だけ。
  それ以外は、ebmgen が場所付きの生成時の error にする (今と同じ)。黙って落とす事は無い。

## 動機

- **enough to represent formats**。中身の長さや形が外側の field で決まる形式 (TLV の値を後で型として読む、
  圧縮の前の生の byte 列を持っておく) は、今は書けないか、`[n]u8` のまま利用者が自分で読むしかない。
- **write once generate any language code**。今は ebm2go が読み書きを黙って落とし、ebm2c が今の入力から読み、
  他は nullptr で止まっていた (3812d4e14 で生成時の error にした)。全言語で同じ意味にする。

## 作り方

EBM に新しい形は足さない。`SUB_BYTE_RANGE` の `SubByteRangeType.expression` (今は使われていない) を使う。

- decode: `SUB_BYTE_RANGE { range_type = expression, stream_type = INPUT, expression = self.data }`。
  生成器は `expression` の byte 列の上に読み口を作り、その中で x を読む。読み終えて余れば失敗にする検査は、
  subrange と同じ物 (require_whole_subrange_read) を ebmgen が付ける。
- encode: x の位置ではなく、format の encode の始め (下の「encode の順序」) に次を置く。
  1. `tmp :[..]u8` を局所変数として宣言する。
  2. `SUB_BYTE_RANGE { range_type = expression, stream_type = OUTPUT, expression = tmp }`。
     生成器は空の書き口を作り、その中で x を書き、書けた byte 列を `tmp` に入れる。
  3. n が同じ format の整数の field そのものなら、`tmp` の長さが n の型に入るかを検べる (入らなければ encode の失敗)。
     `[4]u8` のように長さが定数の `data` は、`tmp` の長さが違えば encode の失敗。
  4. ここまでが全部済んでから object を変える: `self.n = len(tmp)`、`self.data = tmp` (普通の代入。union の中の
     field への代入は ADR 0065 の形のまま)。定数長の `data` は要素ごとに写す。途中で失敗した encode は object を
     元のまま残す。n が式 (`[n * 2]u8` など) や union の型の field なら n は変えず、`tmp` の長さを
     その式と比べ、合わなければ object を変える前に encode の失敗にする。
- 2 度 encode しても同じ byte 列になる (1 度目で `data` と n は x から作った物になり、2 度目も同じ物を作る)。
- この機能を使わない format の encode は、signature も中身も変わらない。
- 位置 (2027-01-02 に直した): x の中の `input.offset`、`input.bit_offset`、`input.align` は byte 列の先頭から 0 で数え、
  読み終えた (encode では作り終えた) 後の外の位置は、前の値のまま。最初の版は外と同じ数え手を進めていて、
  どの言語でも x の後の位置が `data` の長さだけ大きくなり、x の中の位置は 0 から始まらなかった。
  ebmgen の `lower_runtime_state` が、範囲の前後に「位置を局所変数に置く、0 にする、戻す」を置く。生成器は何もしなくてよい。
  出力の buffer を倍にして書き直す go の bit stream と ts は、書き直す前に位置も戻す。rmw は自分で位置を数えるので、この文を飛ばす。
  試験は `src/test/input_from_bytes_offset.bgn`。
  x の型や引数に直に書いた位置 (`x :[input.offset]u8(input = data)`) は、外と byte 列のどちらで数えるかが決まって
  いないので、ebmgen と nast は断る (試験は `test/refused` の `input_from_bytes_position`)。
- 生成器が書くのは 2 か所だけ: 「byte 列の上の読み口」と「書き口の中身を局所変数へ」。
  既定の visitor に hook (`sub_byte_range_bytes_wrapper`) を 1 つ足し、hook の無い生成器は生成時の error
  (`field <name>: \`input = <bytes>\` ... is not supported yet`) にする。黙って今の入力から読む事は無い。
  `sub_byte_range_spelling` を持つ生成器 (dart、kotlin、lua、php、swift) は、その綴りから既定の visitor が書く。

生成器ごとの今 (2026-12-29):

- 書く: go、cpp、python、rust、ts、java、csharp、scala、zig、ruby、hike、dart、kotlin、lua、php、swift、c、llvm、rmw、elixir
  (swift は手元に toolchain が無く、生成した物を見ただけ)。nast の go と ts も書く (問い 8)。
- llvm: decode は data の byte 列の上の Stream で読む。encode は出力の offset より後ろの空きに x を書き、realloc で
  写した物を変数の vector にする。llvm の他の vector と同じく、解放はしない (元の data も)。
- rmw: EBM の OpCode は足さない。interpreter の scratch の flag (from_bytes_flag) で、PUSH_SUB_INPUT は data の
  byte 列を入力にし、POP_SUB_OUTPUT は書いた byte 列を出力から変数へ移す。
- go の bit stream の encode (EncodeBitStream) は、書き口の大きさが固定なので、"not enough space" の間
  大きさを倍にして書き直す。ts も同じく、RangeError の間 ArrayBuffer を倍にする。
- rust の zero-copy では、`data` は `Cow`。decode は `Cow::Borrowed` の時だけ読める (他は decode の失敗)。
  変える encode を配列の要素に呼ぶ所は `to_mut()` で、借りていた配列はその時に写される。
- elixir: 値は変わらないので、encode は渡された object を変えられない。書かれた byte 列は x から作った data と n に
  なるが、それを object として見るには decode し直す。
- 断る (生成時の error): p4、wuffs、z3。ascii は図に x を描かず、図の下に `data` から読む事を書く。

### C (ebm2c)

C の encode は、呼んだ側の固定の buffer (か emit) に書くだけで、memory を確保する手段も解放する手段も無かった。
`EncoderInput` の末尾に 3 つを足す (公開の型が変わる。末尾なので、位置で初期化している利用者も compile は通る。
-Wextra では missing-field-initializers の警告が出る):

- `grow(self, size)`: `size` byte がもう入らない時に、buffer を伸ばす (data と data_end は動いてよい。realloc と同じく
  中身は全部残す。bit の field は offset を進める前に、offset より後ろの byte に書きかけを置くため)。
- `reserve(self, vector, size, elem_size)`: `DecoderInput.reserve` と同じ形。x から作った byte 列の領域を作る。
- `free_input`: `data` の元の byte 列を `free_input->free` で解放する。

helper の型は全 format で共通 (`EBM_C_HELPERS` の hash) なので、3 member は機能を使わない format にも常にある。

encode の中身:

1. reserve か free_input が NULL なら、何も変えずに失敗する。固定長の `data` は確保しないので要らない。
2. x を、出力の offset より後ろの空き (`EbmScratchEncoder`、emit は NULL) に下書きする。ここでは何も確保しないので、
   途中の return (macro、入れ子の encode) がどこで起きても漏れない。下書きの grow は親を伸ばしてから指し直す。
   入れ子の下書きは、下書きの後ろにさらに置かれる。
3. 書き終えたら reserve で領域を作って写す。この後の長さの検査で失敗した時は、その領域を解放してから return する
   (ebm2c の ERROR_REPORT)。
4. `data = tmp` の所で、元の `data` を free_input->free で解放してから差し替える。
- 失敗した時、object は元のまま、確保した物は残らない。下書きは親の写しの上なので、親の offset も動かない
  (offset より後ろの中身は変わりうる)。
- free は reserve の作った物を解放し、作っていない物 (decode の入力を指す byte 列、利用者の置いた領域) は放っておく事。
  decode の byte 列で既にある約束と同じ。grow と reserve は、encode の作った EncoderInput でも呼ばれるので、
  self の member だけを使う事。
- 値で写した object は byte 列を共有する。片方の encode は、もう片方の指す `data` を解放する
  (unictest の accessor の検査は、encode では解放せず、最後にまとめて解放する)。
- subrange の窓 (固定長の写し) は grow しない。窓を作る前に親を伸ばす。
- `--omit-union-tag` では、free と getter が union の case を条件で選ぶ。encode が作り直す n を、union の case を選ぶ
  条件が読んでいれば、ebm2c が生成時に断る (option を知っているのは ebm2c)。

grow を見る枝は、空きが足りない時の枝の中だけにある。それでも、既定で入れると、grow が NULL の encode も
遅くなる。dns_packet の encode で約 8% 遅く、.text は約 6% 大きくなった (-O2)。枝が return で終わらず書く所へ合流するので、
call が変えたかもしれない値をその後で読み直すためと見ている。そこで grow は、`EBM_C_ENCODER_GROW` を最初の生成物より前に
define した時だけ使う。既定では macro が 0 になり、.text と速さは int-1229b と同じ (example の 274 file で .text の
合計 2492327 → 2494231 byte。差は出力の subrange の窓を持つ 31 file の数 byte。dns_packet の encode は同じ速さ)。
既定のまま grow を設定して空きが足りない時は、失敗の文の末尾に " (grow needs EBM_C_ENCODER_GROW)" が付く。
この文字列で .rodata は約 13% 増える (1395637 → 1577521)。別の 1 つの文字列を 2 度目の error として出す形なら .rodata は
増えないが、.text が 3.8% 増える。有効な file と無効な file を 1 つの program に混ぜてもよい (helper の型は同じ、
grow の関数は static)。

## 問いと答え

### 1. 元の値を上書きする事と、const / `&self` の encode

encode が object を書き換えるので、encode は「self を変える関数」になる。

- **案 M1 (推奨、決まった意味のまま)**: その format の encode に `is_mutable` を付ける。C++ は const の付かない
  encode、Rust は `&mut self` になる。その format を field に持つ format の encode も同じにする (上へ伝える)。
  失う物: その format と、それを含む format は、const の object (C++)、`&` の参照 (Rust) から encode できない。
  公開の API の形が、`input = data` を足すだけで変わる。要素の配列 (`[k]A`) の encode は、Rust で要素を
  `&mut` で回す必要があり、生成器の直しが要る (推測)。最初は確かめた言語だけ通し、駄目なら生成時の error。
- 案 M2 (const が要る利用者が出たら): object を変えない。encode の始めに作った `tmp` を、`data` を書く所では `self.data` の代わりに書き、
  n を書く所では `len(tmp)` を書く。const はそのまま。失う物: encode の後の object は、書いた byte 列と違う
  `data` と n を持ったまま。n を書く所と `data` の長さの検査の両方で置き換えが要り、n が他の field の長さや
  条件にも使われていると、そこも置き換えないと書いた物と検査が食い違う。直す所が M1 より広い。
- 案 M3: 利用者が encode の前に呼ぶ関数 (`sync_data()` など) を生成する。const の encode のまま。
  失う物: 呼び忘れると古い `data` が書かれる。決まった意味 (「利用者が入れた値は使われない」) と合わない。

### 2. 同じ値に 2 通りの書き方がある x

x が varint のように同じ値を 2 通りに書ける型だと、decode した入力の `data` と、encode が x から作り直した `data` は
違う byte 列になりうる。decode → encode で byte が変わる事がある。language.md に書く。

### 3. encode の順序

n と `data` は x より前に書かれるので、x から作る byte 列は、n を書くより前にできていなければならない。
x、`data`、n が同じ文の並び (format の本体、または同じ if の枝) に直接ある時、その並びの始めに上の 1〜4 を置く。
x の値を読むのに使う他の field は、encode では object に入っている値なので、並びの始めでも同じ値になる。

### 4. if の中

- x、`data`、n が同じ if の同じ枝に直接ある: その枝の始めに置く。動く。
- 枝が違う、入れ子の深さが違う (例: n は外、`data` と x は if の中): 枝の始めでは n がもう書かれている。
  format の始めに置くには、x がある事を表す条件を前に出して評価する必要があり、その条件が n や `data` を
  読んでいると、書き換えの前後で違う値になる。**最初は生成時の error** にし、要る形式が出たら広げる。

### 5. 2 つの field が同じ `data` を指す時

decode は、どちらも `data` の先頭から読む (読み口は field ごとに作る)。
encode は、2 つから作った byte 列が違う時にどちらを `data` にするかが決まらない。**2 つ目を生成時の error**
にする (場所は 2 つ目の field)。比べて違えば失敗、という案は、同じ物を 2 度書く利用者が少ないので後回し。

### 6. endian と bit

x は、x の位置で有効な endian と bit の順で読む (`data` の位置ではない)。新しい入力は byte の境目から始まり、
x を読み終えた所が byte の境目でなければ、subrange と同じ扱い (余りの検査は byte の単位)。
`input.endian` を変える文が `data` と x の間にあれば、今は生成時の error にする (encode で x を書くのは
並びの始めなので、そこでは変えた後の endian がまだ効いていない)。

### 7. 逆の変換の分からない byte 列 (繋いだ物、fn の戻り値)

- **案 G1 (推奨、今)**: 生成時の error のまま。失う物は無い (今と同じ)。要る形式が出た時に決める。
- 案 G2: decode だけ許し、encode を実行時の error にする。読むだけの用途 (分割した payload の再組み立て、展開)
  が書ける。失う物: 読めるのに書けない format ができ、round trip の試験が通らない。生成器は decode の側だけで済む。
- 案 G3: `input = input.from(bytes_of(..), encode_fn)` のように、逆を 2 つ目の引数で書く (input.map と同じ考え)。
  公開の構文が増えるので、この文書では決めない。

### 8. nast

nast は `input = data` を見落とし、x を今の入力から読んでいた (確かめた)。最初の段として、場所付きの
「nast ではまだ」の error にした (`lowering::bytes_input`)。

2027-01-02 に nast の go と ts へ入れた (`lowering/from_bytes`)。意味は同じで、違いは次だけ:

- 大きさだけを数える口 (go の `EncodedSize`、ts の `encodedSizeX`) は object を変えない。`data` の所は x の大きさ、
  n の所は n の幅で数え、後ろの式に出る n と `data.length` は x の大きさに読み替える。ebm2go は `input = data` のある
  format に大きさを数える口を作らず、ebm2ts にはどの format にもこの口が無いので、比べる相手は無い。
- 作り直すのは、並びの始めではなく、n と `data` の先に来る方 (n が bit の群にあれば群の始め) の直前。
- nast だけが断る物: x が state や入力の中の位置を使う、x が `data` の後で定義した変数を読む、間に return がある、
  format の fn が n か `data` を読む、n が分岐と同じ byte にある、`data` 自身が `input = ` か値を持つ、
  同じ byte 列から自分をもう一度読む。どれも場所と理由の付いた生成時の error。

## 試験

src/test に 1 つの .bgn と入力:

- ちょうど読み切る、1 byte 余る (失敗)、1 byte 足りない (失敗)、0 byte (x が 0 byte で読める型と、読めない型)。
- `data` の中に可変長 (x が `len :u8; body :[len]u8` の format)。
- encode の途中で失敗した時 (n に入らない長さ) は、object が元のまま。
- 2 度 encode しても同じ byte 列。
- encode が `is_mutable` になった format を、入れ子の field、配列の要素、union の枝に持つ format が、全言語で compile できる。
- この機能を使わない .bgn の生成物は、変更の前後で同じ。
- encode で `data` に違う値を入れても、x から作った byte 列が書かれる (unictest は decode の後の値を書くので、
  手で書いた driver で 1 言語ずつ確かめる)。
- refused の input_from_bytes は、残る書けない形 (`input = f(data)`、if の枝の違い、同じ `data` を 2 つ) に差し替える。

置いた所: `src/test/input_from_bytes.bgn` と `test/binary_data/input_from_bytes/` (unictest)、
`test/input_from_bytes/run.py` (手で作った object の encode。python、go の 3 つの書き方、cpp、rust と zero-copy、ts、
c を固定の buffer、`EBM_C_ENCODER_GROW` で空から 1 回ずつ別の場所へ伸ばす buffer、emit で。c は ASan と LeakSanitizer で、
入れ子 (N) と subrange の窓の中 (W) も。llvm は IR を C の driver と ASan で (vector を解放しないので漏れは見ない)。
rmw は ebm2rmw の `--modify-fields` で object を作り、`--encode-count 2` で 2 回 encode し、`--print-fields` で
失敗した後も含めて n と data を読む。llvm と rmw も N と W まで)、
`test/refused/cases/input_from_bytes_*.bgn`、nast の `testdata/refused_values.bgn` と
`test/from_bytes_test.py` (手で作った object の encode と、大きさを数える口が object を変えない事。go と ts)。

## これは X を意味しない

- `data` の位置で x を読み直すのではない。x は `data` の byte 列という別の入力から読む。今の入力は動かない。
- `input.map` (ADR 0068) の B と C を作ったのではない。B と C は「変換の後の byte 列」を新しい入力にする事で、
  ここで足す「byte 列の上の読み口」はその部品になるが、変換そのものは扱わない。
