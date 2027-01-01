# ebm2elixir は書き換えを束ね直しに変え、書き換わる変数を block の値として渡す

## 日付

2026-12-29

## 判断

Elixir の値は書き換えられない。EBM の代入、loop の中の更新、途中の return を、次の形に変える。

1. **書き換え = 束ね直し**。`x = v` はそのまま、`this.a.b = v` は `this = %{this | a: %{this.a | b: v}}`。
   if と loop は「中で書き換わり、外で宣言された変数」の組を値として返す。loop は状態を引数に取る関数と、
   それを回す runtime の再帰 (`Runtime.loop(state, fn state -> {:cont, state} | {:halt, state} end)`)。
   process dictionary や `:atomics` は使わない。
2. **途中の return, break, continue は throw しない**。文の並び `S; R` で、S から抜ける道があれば R を
   S の抜けない側の枝に入れる。抜けない枝が 2 つ以上なら `{:next, 状態}` と `{:done, 値}` に分けて `case` で受ける。
3. **失敗は中では `raise`、外では値**。中は `Error` (`kind`、`path`、`message`、`offset`、`needed`) を投げ、公開の関数だけが rescue する。
   - `decode(binary)` → `{:ok, value, rest}` | `{:error, error}`
   - `encode(value)` → `{:ok, binary}` | `{:error, error}`、`encode_to_iodata(value)` は iodata のまま。
   - kind は ADR 0074 の 5 つと同じ名前: `:short_input` `:invalid` `:value` `:short_output` `:unsupported`。
     文も ADR 0074 (`<format>.<field>: <何が起きたか>`)。まとめた 1 つの pattern が合わない時は、runtime が
     field ごとの byte 数から、入力が終わった field を見つける。
     長さの決まった subrange の中の不足は、subrange を読む所で `:invalid` に変える (入力全体の終わりでの不足は変えない。ADR 0074 の表)。
     runtime が見つける失敗 (添字、0 割り) は、decode からなら `:invalid`、encode からなら `:value`。
     失敗の形は最初 `{:error, kind, message}` だったが、項目を足せる struct に変えた。`offset` は、読む側が
     残りの binary しか持たないので、失敗した時に残りの byte 数から求める (range を出るたびに、その後ろの
     byte 数を足し、公開の decode で入力の大きさから引く)。成功する道には何も足さない。
     `:short_output` は、書く先が伸びるので出ない (他の言語と同じ 5 種類にするために型にだけ置く)。
4. **読むのは binary の pattern、書くのは iodata**。reader は残りの binary そのもの、writer は iodata。
   幅の決まった整数と float が続く所は 1 つの pattern にまとめる。
5. **値**: format は struct、union の枝は `%{arm: :名前, field: ...}` という map (module を作らない) で、
   触るのは getter と setter。enum は atom で、名前の無い値は整数のまま。byte 列は binary、他の配列は list。
   整数の `+ - *` と `<<` と `~` は型の幅で切る関数を通す。NaN と無限大は BEAM の float に無いので
   `:infinity` `:neg_infinity` `{:nan, bits}` で持つ。
6. **名前**: module は全部 `Bgn.<.bgn の file 名>.<format 名>`。module の名前は VM の全体で 1 つなので、runtime も
   file ごとに持つ。`--module-name` で変えられる。関数と変数は大文字で始められないので、その名前だけ
   snake_case にする。変えた後の衝突は生成時に見つけて `_` を付ける。

## 動機

- write once generate any language code: EBM の lowering を変えずに、書き換えの無い言語に届くかを見る。
- 「どの変数が書き換わるか」と「文から抜ける道があるか」は言語に依らない。
  `src/ebmcodegen/stub/state_flow.hpp` に置き、Haskell や OCaml の純粋な生成器も同じ答えを使えるようにする。
  違うのは書き方だけ (Elixir は組を返す if、Haskell は State か引数、OCaml は組を返す if)。
- 解析の漏れは静かに誤った code になる。生成器は代入を書くたびにその変数を記録し、解析の答えに無ければ
  生成を error にする。

## 試作の結果

10 万個の `kind :u8, len :u16, data :[len]u8, crc :u32(little)`。中央値 (15 回)、ms。他の process が動く機械で
測り、形を交互に流してもいないので、数割の差は誤差と見る。順位を決めたのは 2 倍前後の差だけ。

| 形 | data 8 byte | data 200 byte |
| --- | --- | --- |
| 束ね直し、runtime の loop | 151 | 266 |
| 同、外側に rescue | 155 | 158 |
| 束ね直し、`defp` の再帰 | 139 | 166 |
| 束ね直し、`Enum.reduce_while` | 167 | 241 |
| 束ね直し、pattern をまとめる | 110 | 70 |
| `with` の連鎖 | 108 | 184 |
| process dictionary | 280 | 428 |
| 位置だけ `:atomics` | 217 | 351 |
| 書く: iodata、field ごと | 66 | 143 |
| 書く: iodata、まとめる | 52 | 105 |
| 書く: binary に足す | 72 | 82 |

- 書き換えを真似る 2 つは、どちらの大きさでも束ね直しより遅い。
- rescue を外側に 1 つ置く費用は見えない。`with` は速さでは負けないが、失敗を持ち帰る形が全部の関数と
  全部の式 (添字、0 割り) に広がるので採らない。
- list の添字は O(n)。2 万要素を添字で回すと `Enum.at` で 5.6 秒、先に tuple にすると 1.4 ms。末尾への `++` も
  2 万回で 4.5 秒。どちらも生成 code の loop の中に出してはならない。

## 作って分かった事

- **変数は文の id ではなく、参照の id で見分ける**。EBM は内容の同じ文を 1 つにまとめて別名を付けるので、
  `stmt.id` で見ると、名前の無い 2 つの変数が 1 つに見える。名前の無い field も同じ。
- **loop の中で足すだけの配列**は前に積んで最後に向きを直し (`Runtime.gathered`)、**添字で読むだけの配列**は
  loop の前に tuple にする (`Runtime.index_table`)。どちらかを決めるのは `state_flow.hpp`。
  長さの決まった配列に loop の中で添字で書く所 (`Runtime.put`) は、今も 1 回が O(n)。
- **対象の文が別の文に lowering されている時、hook が先に取ると中身が消える**。関数の中の `:"<"` は
  「読む」の lowering の中に比較があり、読む hook が先に取って比較が黙って抜けた。
  Dart の生成 code と失敗の文を数えて比べ、ほかに抜けが無い事を確かめた。
- Elixir 1.20 は、いつも同じ値になる条件に warning を出す。`if off` の枝の中でもう一度 `off` を調べる code が
  EBM から出るので、枝の中で真と分かっている変数の検査は出さない。

## これは X を意味しない

- bit の field を `<<version::4, ihl::4>>` で読む、という意味ではない。EBM は bit の field を 1 つの整数に
  まとめてから出すので、最初はそのまま mask と shift で読む。pattern にするのは後で、速さを測ってから。
- `%Format{}` をそのまま作ってよい、という意味ではない。入れ子の format の初期値が要る物は `new/0` が作る
  (struct の既定値は compile の時に決まり、互いを含む format では作れないため)。
  そう作った値の中の struct は `nil` で、`encode` は `:value`、`set_` と `fn` は同じ内容の例外、getter は `nil` になる。
  使う struct は関数の引数の pattern (`%{head: %{}} = this`) で先に調べる。配列の要素と枝の中の struct は、
  使う所で調べる (`Runtime.there`)。`BadMapError` を rescue する形は、生成器の誤りまで値の誤りに見せるので採らない。
  調べる費用は測れなかった (2 万個の struct の配列、struct 2 つの struct、DNS の問い合わせの encode。9 回の中央値の差が 3% 以内)。
- `Error` を呼ぶ側が rescue しなくてよいのは `decode` `encode` `encode_to_iodata` だけ。getter と、.bgn に
  書かれた関数は `Error` を投げる事がある。
- encode が渡された値を変える、という意味ではない。encode の中の代入 (`input = data` の data と長さ) は書く byte 列
  だけに効き、変わった後の値は返さない (ADR 0070)。

## 代替案

- **`throw` で return を表す**: 生成は簡単だが、値を返すだけの関数が loop のたびに try を持ち、末尾再帰でなくなる。
- **書き換わる変数を、生成した文字列から後で集める**: 漏れは無いが、文字列を後で差し替える事になり、
  他の言語が使えない。記録と突き合わせる検査にだけ使う。
- **union の枝を `{:tag, 値}`**: 枝は field を複数持つので、結局 map が要る。
