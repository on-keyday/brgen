# subrange は最後まで読む。読み残しは decode の失敗

## 日付

2026-12-27

## 判断

`x :T(input = input.subrange(n))` の decode は、T を読んだ後に n byte の中で読んでいない byte が残っていれば失敗にする。
余りを許す形式は、T の最後に `rest :[..]u8` と書いて受ける。全言語で同じにする。

## 動機

- **enough to represent formats**。読み残しは、多くの場合 .bgn に field が足りないことを表す。黙って捨てると、
  書き漏らしに気付けない。
- 読めた物は書き戻せるようにするため。長さの field は元の n のまま残るので、余りを捨てた object は、
  encode で長さが合わず失敗する (書いた長さと宣言した長さの検査)。
- **write once generate any language code**。これまでは go の std-io だけが失敗にし、他は次の field へ進んでいた。
  同じ .bgn の同じ入力の結果が、言語と option で変わっていた。

失う物: 余りのある入力は、.bgn を直すまで読めない。仕様が後の版で末尾に field を足すと、古い .bgn は
`rest` を書いていない限り、新しい版の入力を読めない。

## 具体例

```
format Item:
    a :u8

format Packet:
    n :u8
    x :Item(input = input.subrange(n))
    tail :u8
```

| 入力 | 結果 |
| --- | --- |
| `01 0a ff` | a = 0x0a、tail = 0xff |
| `02 0a 0b ff` | 失敗 (0b を読んでいない) |

余りを受ける時は、T に書く。

```
format Item:
    a :u8
    rest :[..]u8
```

`02 0a 0b ff` は a = 0x0a、rest = `0b` になり、同じ byte 列に書き戻せる。余りが無ければ `rest` は空になる。

ebmgen (`convert/statement.cpp` の `require_whole_subrange_read`) が、subrange の読みの直後に
「残りの byte 数が 0 でなければ失敗」を足す。EBM の構造は増えず、各言語の生成器も変えない。
go の `io.Reader` から読む形だけは、これまでの検査 (`io.LimitedReader.N`) を使い、足した検査を省く。
残りの長さを聞くと、subrange を丸ごと memory に読むことになるため。

同じ規則になる場所:

- offset 付きの `input.subrange(n, off)`。off から n byte を読み切る。
  (規則はこうだが、2026-12-27 の時点で off の位置から読む生成器は c だけ。go は読まずに飛ばし、
  他は off を見ずに今の位置から n byte を読む。別に直す)
- 入れ子。それぞれの subrange の終わりで見る。
- `if` / `match` の中の field。
- `[..]T`。要素を終わりまで読むので、余りは要素の途中で切れる時だけで、それは要素の読みの失敗になる。
- `[k]T`。k 個読んだ後に残れば失敗。
- `input = <byte 列>`。byte 列を読み切る。

## これは X を意味しない

- **入力全体を読み切る、という意味ではない。** 最も外の format の後ろに byte が残っていても、decode は成功する。
  続けて次の message を読む使い方があるため。
- **`input.subrange(.., off)` には効かない。** 始まりだけを書いた形で、終わりが宣言されていない。
- **bit の余りは見ない。** 数えるのは byte。bit 単位で読む形 (`--very-slow-bit-ops`) では、最後の byte を
  途中まで読んで終わっても、余りとは見なさない。
- **`rest` は予約語ではない。** 名前は何でもよく、効くのは最後の `[..]u8` の方。

## 代替案（あれば）

- **余りを黙って読み飛ばす** (go の std-io 以外の、これまでの動き): 却下。書き漏らしに気付けず、読めた object が
  書き戻せない。
- **読み飛ばすが警告を出す**: 却下。生成した decode に警告を返す道が無い。
- **余りを許す印を subrange の引数に足す**: 却下。文法が増え、余りの中身も残らない。`[..]u8` で足りる。
