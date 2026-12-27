# C の union は、書いた case を tag に覚える

## 日付

2026-12-27

## 判断

ebm2c は、union を持つ struct に member `case_of_<f>` (tag) を足し、decode と setter が書いた case
をそこに入れる。free、getter、encode は条件でなく tag で case を選ぶ。

- 番号は format ごとの enum `<Format>_case` の定数: `<Format>_CASE_NONE = 0`、`<Format>_CASE_<g> = n`
  (g はその case の最初の field、n は 1 から)。同じ g が 2 つ以上の case にあれば `<Format>_CASE_<g>_<n>`、
  名前の付いた field の無い case は `<Format>_CASE_<n>`。`<f>` は union の最初の case の最初の field。
  .bgn の field や他の生成名と重なれば、method の名前と同じく `_` を足す。
- decode と setter (INIT_CHECK の `union_init_decode`、`union_set`): tag が別の case なら union を 0 に
  して tag を書く。setter で別の case に替えた時、前の case が allocate した物は free しない (setter には
  FreeFunctionInput が無い)。今までも上書きで同じく残っていた: leak になるが、二重 free にはならない。
- getter (`union_get`): 条件が成り立ち、tag も一致する時だけ値を返す。他は getter の最後と同じ (NULL など)。
- encode (`union_init_encode`): 条件の選ぶ case と tag が食い違えば失敗し、last error に field の名前と
  理由を渡す。条件がどの case も選ばない時は、tag が残っていても書かずに成功する (今までと同じ)。
- free: 条件の代わりに `tag == <定数>` で case を選ぶ。tag が 0 なら何も free しない。
- どの case にも field の無い union (検査だけの `if`) には tag を付けない: 読む物が無い。
- 置き場所: struct の全ての tag を、先頭から続く 1 / 2 byte の整数の直後 (最初の大きい member の前) に
  並べる。alignment の為の隙間に入る事が多い。
- header に 1 行: 「A union holds the case that its case_of_* field names. When you write a member of a
  union directly, set that field to the constant of the case too (0: no case).」

`--omit-union-tag` (`config.c.omit_union_tag = true`) は tag を足さない。struct の大きさは tag の無い時と
同じで、free は union が全部 0 なら何もせず、他は条件で case を選ぶ (28f333616 と同じ)。header には
「条件の field を変えたら、先に free するか setter で書き直す事」を 1 文で書く。

## 動機

C には tag 付きの union が無く、今までの free、getter、encode は条件を毎回評価して case を選んでいた。
decode の後に利用者が条件の field (`kind` など) を変えると、別の case の member として読み、free する。
`kind :u8; len :u8; match kind: 1 => a :[len]u16, 2 => b :[len]u8` に `02 03 'abc'` を decode して
`kind = 1` にすると、AddressSanitizer で:

- free: 入力の途中を指す b の data を a の vector として free する (attempting free on address which was
  not malloc()-ed)。
- getter / encode: 3 byte の b を u16 の vector として 6 byte 読む (heap-buffer-overflow)。

ほかの言語は case を型で持つ (C++ の std::variant など) ので、この食い違いが起きない。C でも同じ
INIT_CHECK を使い、case を書いた所で覚える。

## 失う物

- struct の大きさ: example/ の union を持つ 126 file のうち 65 file、173 struct が大きくなる。増えるのは
  合計 1238 byte、中央値 8、最大 32 (隙間に入れず union の直後に置くと 373 struct、合計 4141 byte、
  最大 168 だった)。
  多くは 1 byte の tag が次の member の alignment で 8 byte になる分。
- union に直接書く利用者は、tag も書かなければならない。書かなければ getter は NULL、encode は失敗、
  free は何もしない (間違った free の代わりに leak)。
- tag は公開の struct の member になる。

## 代替案

- **文書だけにする** (`--omit-union-tag` の形): 安全は利用者任せのまま。memory を減らしたい人の為に
  option として残した。
- **tag を union の直後や struct の末尾に置く**: 大きさが 3 倍ほどになる (上の数)。
