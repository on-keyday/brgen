# ebm2wuffs の subrange は、親の reader の位置を数えて区切る

## 日付

2026-12-27

## 判断

ebm2wuffs は、decode の `input.subrange(n)` (SUB_BYTE_RANGE, INPUT) に専用の reader を作らない。

- 入る時に、親の reader の絶対位置 `position()` と n を局所変数に取る。子は親の reader をそのまま読む。
- window の残りは `n - (position() - start)` で数える。
- 子が終わった時に位置が window の終わり (start + n) でなければ、decode を失敗にする。読み過ぎも読み残しも失敗である。
- 読み残しを失敗にするのは、全言語で揃える決定 (ADR 0060) に従う。余りを許す形式は、T の最後に `rest :[..]u8` と書いて受ける。offset 付き、入れ子、空の subrange、`[..]T` も同じ規則である。
- この検査は `ebm2wuffs::write_window_leftover` (visitor/entry_before_class.hpp) の 1 か所で生成する。ebmgen の lowering が「残り 0」の assert を入れるようになれば、ここを消す。
- 子の decode 関数へは、window を struct の field `ebm2wuffs_win_start` と `ebm2wuffs_win_end1` (終わり + 1。0 は window 無し) で渡す。呼ぶ側が呼ぶ前に receiver に入れる。子の中の GET_REMAINING_BYTES は window の終わりまでを数える。GET_STREAM_OFFSET は window でも入力全体の始めから数える (ADR 0038)。Wuffs では、一番外の reader の `position()` である。
- window の外の GET_REMAINING_BYTES は、入力が閉じるまで待ち (`yield? base."$short read"`)、閉じてから `length()` を返す。今 buffer にある byte 数ではなく、入力の残り全部になる。

## 動機

- **enough to represent formats**。bgp、tls_record、bson などは、長さで区切った範囲に要素を並べる。今の ebm2wuffs はこの範囲を落としていて (部分入力の変数が何にも結び付かず、`args.tmpN` が無いと check で落ちる)、該当する format は 1 件も生成が通らない。
- **write once generate any language code**。window の扱いは、受け入れる入力の集合で python、rmw と揃える。
- Wuffs の decode は coroutine で、読み込みのたびに yield しうる。範囲を reader の側で絞る `io_limit` は、body の中での suspend を想定していない。check.go に「body の中の yield と `?` 呼び出しを禁止する」TODO があり、std/png も io_limit の中では `=?` だけを使って、yield は外で行っている。位置を数える形なら yield をまたいでも成り立つ。

## 具体例

```
format WithdrawnRoute:
    bits :u16
    in_byte ::= (bits + 7) / 8
    prefix :[..]u8(input=input.subrange(in_byte))
```

生成する形 (概略):

```
win_n = in_byte as base.u64
if win_n > <外側の window の残り> { return "#error" }   // 入れ子の時だけ
win_start = args.src.position()
... 子の読み込み。io は args.src。window の残りは:
    win_used = args.src.position() ~sat- win_start
    (win_used > win_n なら error; そうでなければ win_n - win_used)
if args.src.position() <> win_start ~sat+ win_n { return "#error" }
```

### 受け入れる入力の集合が変わらない理由

- python は `_bgn_read_exact(parent, n)` で n byte を先に読む。親に n byte 無ければ失敗し、子が window を越えて読もうとすれば BytesIO の終わりで失敗する。
- rmw は、PUSH_SUB_INPUT で n byte 無ければ失敗する。
- 読み残しは、ADR 0060 でどの言語でも失敗になる。
- この案では:
  - 子が window を越えて読むのを、読む前には止められない。しかし位置は戻らないので、子が終わった時に「読んだ量 > n」を見れば必ず分かり、失敗になる。越えた読み込みが入力の終わりにぶつかれば、そこで short read として失敗する。どちらの場合も python では失敗する入力である。
  - 親に n byte 無い入力は、子が入力の終わりにぶつかるか、終わりの位置の検査で失敗する。
  - 読み残しがあれば、終わりの位置の検査で失敗になる。
- 失敗した時の error の種類は変わることがある (python の「足りない」が、ここでは short read や `#error` になる)。成功か失敗かは変わらない。
- ADR 0060 が他の言語に入るまでは、読み残しのある入力だけ、他の言語 (成功) と ebm2wuffs (失敗) で結果が割れる。

### 位置の取り方

- Wuffs の `mark()` と `count_since()` は、生成される C では buffer の先頭からの差 (`iop - io0`) である (internal/cgen/builtin.go)。yield の間に呼ぶ側が buffer を詰める (compact) と、値がずれる。
- `position()` は `meta.pos + (iop - io0)` で、compact で meta.pos が進むので、yield をまたいでも絶対位置のままである。こちらを使う。

### 桁あふれと止まらない loop

- 残りは、引き算の前に「読んだ量 > n」を見て error にする。`[..]T` の要素を window の終わりまで読む loop は、その時点で抜ける。
- 要素が 1 byte も読まない場合、loop が終わらないことがある。これは他の言語でも同じで、ここでは扱わない。

### 入れ子

- 内側の n が外側の残りより大きい時は、入る時点で error にする (length_subrange の `SubOuter` / `length_subrange_nested_over`)。python と rmw も、入る時点で n byte 取れずに失敗する。

## これは X を意味しない

- 子が window の外の byte を読まないことを保証するものではない。読んだ後で失敗にするだけである。window の外の byte で token を出したまま失敗する。失敗した decode の出力は使わない前提である。
- encode (OUTPUT の subrange) は対象外。ebm2wuffs の encode は今も stub である。
- 余りを許すかどうかを形式ごとに選べることを意味しない。許すなら `rest :[..]u8` を書く。
- receiver が `this` 自身の decode 関数を、局所の window の中で呼ぶ形は扱わない。field を上書きしてしまうので、生成時の error にする。

## 試験

- 1 byte ずつ渡し、毎回 compact する読み方を、harness (src/ebmcg/ebm2wuffs/unictest.py の C driver) に足す。unictest_runner.json の option set `chunked` (run option `--chunked`) として、名前を分けて全部の input で走らせる。全部を 1 回で渡す今の読み方 (option set `default`) と、結果 (成功か失敗か、token の並び) が同じであることを確かめる。
- 上の形式の failure_case 全部で、成功か失敗かが python と同じであることを確かめる。

## 代替案

- **io_limit + `=?` (std/png の形)**: limit を確実に守れる。しかし子の呼び出しを全部「limit の中で `=?`、外で yield、残りを数え直す」形に作り直す必要がある。しかも同じ関数の中で byte を読む loop (`prefix :[..]u8(...)` のような物) は、中で yield するので、この形にできない。
- **subrange を使う decode を生成時の error にする**: results に出ない input が 40 件以上増える (bgp 10、tls_record 18、length_subrange 9、bson 2、subrange_align 1 と、tcp_segment などの一部)。
- **`mark()` / `count_since()` で数える**: buffer の先頭からの差なので、compact をまたぐと壊れる (上記)。

## 改訂: 読む前に window の残りを見る (2026-12-29)

上では「越えて読むのを、読む前には止められない」とした。成功か失敗かは正しいが、window の外の byte が
届くまで `$short read` で中断し、届いてから失敗していた。stream の利用者は、来ない byte を待ち続ける。

window の中では、読む前に「window の残り >= 読む byte 数」を見て、足りなければ `#validation failed` を返す
(`ebm2wuffs::write_window_room`)。範囲を読む形式の decode だけに生成する。window の終わりの検査は残す。
`#validation failed` は、byte の不足 (`$short read`) と区別できる。詳しい決まりは ADR 0074。
