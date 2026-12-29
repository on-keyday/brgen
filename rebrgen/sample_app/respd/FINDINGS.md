# 生成した code を使って分かった事

ebm2elixir の int-1230d で確かめた。Elixir 1.20.5 / OTP 28。decode の誤った値と crash は見つかっていない (encode は下の 3)。
時間は `:erlang.statistics(:runtime)` (CPU 時間)。他の仕事が動いている machine で測った。

## まだ残る物

困る順。

### 1. 続きが届くたびに先頭から読み直すので、要素の多い配列で時間が 2 乗になる
- したかった事: `RespValue.decode` が `:short_input` なら待ち、届いたら足してもう一度呼ぶ。
- 起きた事: `$5\r\nhello\r\n` を並べた配列 1 つを 1 KiB ずつ届けた (`bench/array.exs`)。

  | 要素 | packet | 1 度に decode | 毎回先頭から | 要素ごと (respd) |
  |---|---|---|---|---|
  | 6250 | 68 | 27 ms | 833 ms | 13 ms |
  | 12500 | 135 | 56 ms | 3821 ms | 26 ms |
  | 100000 (int-1229g で測った) | 1075 | 893 ms | 426350 ms | 327 ms |

  要素が 2 倍で約 5 倍。client が 1 つあれば CPU を使い切れるので、server では遅いだけでなく攻撃になる。
- 避け方 (今も要る。decode の途中の状態は取り出せない): `*<個数>\r\n` を `RespLine.decode` で読み、要素を 1 つずつ `RespValue.decode` し、開いている配列を自分の stack に持つ (`stream.ex`、約 30 行)。配列の検査 (`isLength`、負の数) も自分で書き直すので、`RespArray` の decode は使っていない。
- 直すなら: 生成器。例えば decode の途中を値で返す `{:more, 続きの関数}`。Elixir は変数を書き換えないので、読む所ごとの続きを closure にできるが、速さが変わる。すぐに直せるのは文書 (`elixir_output.md` に書いた)。

### 2. 65 byte 以上の field を持つと、packet の全体が memory に残る
- 起きた事: 64 KiB の packet から 1 つずつ field を残した (1000 個、`bench/memory.exs`)。64 byte なら 0 MB、65 byte なら 64 MB。64 byte までは VM が写すので、短い値で試すと気付かない。
- 避け方 (今も要る。写さないのは仕様): 表に入れる所と、他の process に送る所で `:binary.copy`。`--copy-bytes` は一時的な値も全部写すので使わなかった。
- 直すなら: 文書 (書いた)。

### 3. 中の struct を入れ忘れた値を encode すると、`{:error, _}` でなく例外になる
- したかった事: 入れ忘れも `encode` の `{:error, %Error{kind: :value}}` で知る。
- 起きた事: `RespBulkString.encode(%RespBulkString{})` は `BadMapError` (`term: nil`) の例外。`length_line` の既定の値が `nil` なので、長さを読む所で落ちる。getter と `set_data` も同じ。`RespBulkString.new()` から始めれば `RespLine` が入っている。
- 避け方 (今も要る): `value.ex` は、いつも `length_line` を入れて struct を作る。
- 直すなら: 生成器 (`nil` の struct を `:value` の `Error` にする)。

### 4. 分岐の中の field を持つ値は、1 つの式で作れない
- したかった事: `%RespBulkString{data: "x"}` のように答えを作る。
- 起きた事: `data` は `if` の中なので struct に無く、`length_line` を先に入れてから `set_data`。`RespValue` は `marker` を入れてから `set_bulk_string`。`marker` が合わないと `Error` の例外 (`the value cannot be set`)。`union: %{arm: :arm4, ..}` と直接書くと動くが、番号は .bgn を変えると変わる。
- 避け方 (今も要る。`new` は引数を取らない): `value.ex` で、ただの値 (binary、integer、list、`{:ok, _}`) との変換を書いた。他の code は生成した struct を見ない。
- 直すなら: 生成器 (`RespValue.new(marker: ?$, bulk_string: ..)` のように、条件を決める field から順に入れる関数)。

### 5. 長さの文字列は自分で作る
- 起きた事: `RespBulkString` の長さは 10 進の文字列なので、`Integer.to_string(byte_size(data))` を呼ぶ側が入れる。整合しない時は encode が `:value` で教えるので、誤った byte は出ない。
- 直すなら: .bgn の表し方の話で、生成器では直らない。

### 6. mix に組み込む形が無い
- 起きた事 (今も要る): .bgn が変わったら作り直す仕組みを自分で書いた (`mix.exs` の 25 行)。
- 直すなら: 文書に例を載せる。package にするのは、使う人が出てから。

## 直った物

### 何 byte 足りないかが、文の中にしか無かった
- したかった事: `$1000000\r\n` の後は 1000002 byte 届くまで decode を呼ばない。長すぎる値を、届く前に断る。
- 起きた事: 失敗は `{:error, :short_input, "RespBulkString.data: input ends: 1000000 bytes needed, 5 left"}` で、数は文の中だけ。届くたびに decode するしかなく、大きい bulk string 1 つでも時間が 2 乗になった。decode が binary を照合した後では、`<>` が全体を写し直すため。decode 自体は長さの行しか読まないので安いと思い込んでいて、測るまで気付かなかった。
- 直した形: `{:error, %Error{kind, path, message, offset, needed}}`。`needed` が揃うまで decode を呼ばず、上限を越える長さは届く前に断る (`stream.ex` の `size`)。

  | 1 KiB ずつ届く物 | 前 | 後 |
  |---|---|---|
  | bulk string 1 MB | 40 ms | 0 ms |
  | 2 MB | 171 ms | 1 ms |
  | 4 MB | 802 ms | 1 ms |
  | 20 MB | 測り終わらず (50 秒で止めた。7 回分) | 9 ms |
  | 要素 10 万個の配列 | 401 ms | 419 ms (差は揺れの内) |

  (scheduler 1 つ、3 回の中央値。20 MB の後は 7 回)

## 良かった事
- `:short_input` と `:invalid` の区別で、「待つ」と「切る」がそのまま書けた。途中で切った byte の列を全ての大きさで試し、待つべき所で切る事も、切るべき所で待つ事も無かった (`test/stream_test.exs`)。
- `decode` が残りの byte を返すので、pipeline は再帰 1 つで書ける。
- `encode_to_iodata` はそのまま `:gen_tcp.send` に渡せる。
- module が 1 つの名前の下に入るので、app の名前とぶつからない。warning は出ない。
