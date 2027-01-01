# field の byte 列を変換してから読む (`input = input.map(..)`)

## 日付

2026-12-27

## 状態

決定 (2026-12-27)。「決めた事」の 5 点は、全部推奨のとおりに決まった。最初の段は A。
A は実装した (2026-12-28)。ebmgen は全言語で読み書きする。nast (go、ts) も読み書きする (2027-01-02 に `[..]u8` の map と `input.subrange(n).map(..)` を足した)。ただし、後ろの field の値を探して終わる `[..]u8` の map は、nast では生成時の error。`input.xor` は消し、websocket.bgn と、その写しの test_cases.bgn、full_networks.bgn を A に書き換えた。B と C はまだ。
文中の「確かめた」は実際に動かした事、「推測」は動かしていない事。

## 判断

wire の byte 列を変換してから field として読む時は、subrange と同じ場所に `input.map(X)` と書く。

```
Payload :[len]u8(input = input.map(unmask, unmask))        # A: byte ごと、長さは同じ
rbsp :Rbsp(input = input.subrange(n).map(Unescaped))       # B: 長さが変わる。変換を .bgn で書く
body :[..]u8(input = input.subrange(n).map(z.inflate))     # C: 変換を利用者の code が渡す
```

実装は A から。B は A の後、C は書き方と渡し方だけをここで決め、必要になった時に作る。

## 動機

- 表現力: WebSocket の mask、H.264 と JPEG の詰め物、圧縮、暗号は、どれも「byte 列を変えてから読む」形。`input.xor` は 1 つ目しか書けない。
- 今は黙って誤る。ebmgen は `input.xor` を警告だけで無視するので、EBM の生成器は WebSocket の mask 済みの byte 列をそのまま渡す (確かめた)。

## 分類

| | 長さ | 変換を書く人 | 例 |
|---|---|---|---|
| A | 変わらない。i 番目は i 番目だけで決まる | .bgn の fn | WebSocket の mask |
| B | 変わる | .bgn の format (自分の decode / encode) | H.264 の 0x03、JPEG の FF 00、HPACK の Huffman |
| C | 変わる | 生成 code の利用者 | zlib、AEAD |

## 案の書き方で書いた形式

```
# WebSocket (A)。mask の無い時は fn の中で分ける
fn unmask(b :u8, i :u64) -> u8:
    if Mask == 1:
        return b ^ MaskingKey[i % 4]
    return b
Payload :[len]u8(input = input.map(unmask, unmask))

# H.264 / H.265 (B)
format Unescaped:
    data :[]u8
    fn decode():
        zeros := u8(0)
        for input.remain != 0:
            b := input.get()
            if zeros == 2 && b == 3:
                zeros = 0
                continue
            data[data.length] = b
            zeros = b == 0 ? u8(zeros + 1) : u8(0)
    fn encode(): ...      # 逆。同じ長さ
sps :Sps(input = input.subrange(n).map(Unescaped))

# JPEG (B)。subrange を付けず、終わりは変換が marker を見て決める
ecs :[..]u8(input = input.map(EntropyCoded))

# HPACK (B)。長さが先にある
str :[..]u8(input = input.subrange(len).map(Huffman))

# gzip (C)。終わりは deflate の側が決める
body :[..]u8(input = input.map(z.inflate))
crc32 :u32
```

| 形式 | 書けるか | 確かめた事 |
|---|---|---|
| WebSocket | A で書ける | 同じ変換を fn decode / encode に手で書いた形が go、python、ts で往復した |
| H.264 | B で書ける | 同上 (手で書いた `Unescaped`)。`input.subrange(n)` と組めた |
| HPACK の Huffman | B で書ける | 符号表の一部だけで decode が python で動いた。表は match で書く (配列の定数は構文に無い)。encode は書いていない |
| JPEG の ECS | B で書けるが、今は動く言語が足りない | 2 byte 先を見る `input.peek([2]u8)` が要る。rust は生成できたが、go、python、ts、c、cpp は断る |
| gzip、PNG の zTXt | C | 動かしていない |
| PNG の画像 | **書けない** | zlib の流れが複数の IDAT にまたがる。field 1 つの変換では表せない。chunk をつないでから 2 回目の decode をするのは利用者 |
| TLS の record | C で部分的 | 鍵と連番が要り、連番は record ごとに進む。変換が状態を持つ必要がある (推測) |
| QUIC の header protection | **書けない** | 変換の入力 (sample) が後ろの byte にあり、先頭の byte は一部の bit だけが変わる |

書けない 2 つは、この案の対象にしない。decode の前に利用者が外してから渡す。

## 問いと答え

### 1. 書き方

`input.map(X)` 1 つで A から C を表す。X の種類で決まる: fn なら A、format なら B、state の中の変換なら C。
左から順に適用する。`input.subrange(n).map(F)` は「wire の n byte を取り、それを変換」。`input.map(F).subrange(n)` は「変換した後の n byte」だが、余りの扱いが決まらないので断る。
- 分ける案 (`map` / `transform` / `extern`): 種類が一目で分かる。失う物は、同じ場所に覚える名前が 3 つになる事。
- `input = <byte 列を返す式>` を広げる案: 一番一般的だが、encode で式を逆にたどれない。今も AST と文書にはあるが、実際に動く生成器は無い (下の「先に直す事」)。

### 2. encode

A は逆の fn を 2 つ目に書く: `map(decode の fn, encode の fn)`。XOR も `map(unmask, unmask)` と書く。
1 つだけなら decode 専用で、encode は必ず error。黙って元のまま書く事はしない。これは offset 付きの subrange (ADR 0061) と同じ扱い。
B は format の `fn encode`。無ければ同じく error。
逆が正しいかは generator には分からない。言語の中の往復の試験で見る。
- 1 つなら自分が逆とみなす案: 短い。失う物は、逆でない fn を書いた時に encode が黙って誤る事。

### 3. object に残す物

変換の後だけを残す。B で元の byte 列が 1 通りに決まらない時 (要らない詰め物、圧縮の程度) は、往復で同じ byte 列にならない。
確かめた事: 余計な 0x03 を含む入力は decode でき、encode は書いた長さが n と違うので error になる。長さの field が無い形では、error にならず短い byte 列になる (推測)。
元の byte 列が要る形式 (署名の検査など) は、raw の field を別に書き、decode した後に利用者が変換する。
- 両方残す案: 往復は守れる。失う物は、memory が 2 倍になる事と、片方だけ変えた時にどちらを書くかが決まらない事。

### 4. 長さの field

書いてある長さは、常に変換の**前** (wire の側)。上のどの形式もそうなっている。
encode は「変換して書いた byte 数 == n」を検査する。subrange の検査 (ADR 0051、0060) がそのまま使える。
A は長さが同じなので利用者は困らない。B と C は、書く前に n を知る方法が要る。変換後の長さを返す関数を生成するか、利用者が 1 度 encode するか。B を作る時に決める。

### 5. offset、remain、error の位置

| | `input.offset`、align | `input.remain` | error の位置 |
|---|---|---|---|
| A | wire と同じ | wire と同じ | wire |
| B、C の中 | 変換後の 0 から | 変換後の残り | field の名前と、変換後の位置 |

読み残し (ADR 0060) は 2 か所で見る: 変換が取った範囲を読み切ったか、変換後の byte 列を中の format が読み切ったか。
offset 付きの subrange (ADR 0061) は、変換後の byte 列の中では断る。wire の位置と混ざるため。

### 6. 関数の渡し方

`map` の引数は値ではなく、生成時に決まる**名前**。変数や式は書けない。関数の値を持てない言語があっても困らず、直接の呼び出しになる。
A の fn の型は `fn(b :u8, i :u64) -> u8` に固定。違えば生成時の error。
fn は、その field より前に読んだ field だけを使える。後の field を使えば生成時の error。
鍵が無い時 (Mask = 0) は fn の中の if で書く。`input.xor` の「鍵が無ければそのまま」のような暗黙の動きは持たない。
fn が失敗すれば decode / encode が失敗する (ADR 0057 の規則)。

### 7. C を利用者が渡す方法

`state` に変換の組を持たせ、state と同じ経路で入れ子の format まで届ける。
変換は 2 つの関数の組: decode は「入力の byte 列 → 出力と、使った byte 数、または error」、encode は「byte 列 → byte 列、または error」。使った byte 数は gzip のように後ろに field が続く形で要る。
渡されていなければ、その field で必ず error。
確かめた事: `state` の中の関数の型は構文としては読めるが、使うと ebmgen が断る。本体の無い fn は構文に無い。つまり src/core と ebmgen の両方に変更が要る。
- decode の引数で渡す案: 渡し忘れが compile error になる言語が多い。失う物は、入れ子の全 format の引数が変わり、公開 API が崩れる事。

### 8. 速さと写し

変換した field は必ず新しい byte 列になる。zero-copy の option (Rust の Cow、Go の slice) でも、この field だけは写す。
確かめた事 (Go、64 KiB): 写すだけ 97 µs、fn を直接呼ぶ loop 174 µs、関数の値を通す loop 391 µs。6 の「名前」で直接の呼び出しになるので、generator が fn の中身を展開する必要は今は無い。他の言語では測っていない。

実装の後に測った事 (2026-12-28、64 KiB の mask 付き frame、2000 回の平均、3 回の最小、µs。他の task が動いていて load は 3.6〜4。生成した code を手で直して測った):

| 言語 | 形 | decode | encode |
|---|---|---|---|
| Go | 生成のまま | 191 | 126 |
| Go | (a) 写し先を長さで確保 (`make([]uint8, 0, n)`) | 124 | 131 |
| Go | (a) と、fn を loop の中に展開して鍵の getter を外へ (b) | 78 | 131 |
| Go | encode の 1 byte の配列を止め、直接 append | 233 | 102 |
| C++ | 生成のまま | 115 | 241 |
| C++ | field へ move | 109 | 229 |
| C++ | move と reserve (a) | 101 | 227 |
| C++ | (a) と鍵の getter を外へ (b) | 107 | 232 |
| C++ | encode を vector に貯めて 1 度に write | 112 | 146 |

map の無い同じ形は、decode も encode も 2 µs 以下。Go の「直接 append」の行の decode (233) は生成のままと同じ code で、揺れの大きさを示す。

- (a) は Go の decode で 35% 速い。C++ では 10% ほどで、揺れと区別しにくい。EBM の今の形では、写し先を作る時に長さが分からない。長さを持つ vector の初期化 (または reserve) を EBM に足し、各生成器で書く事が要る。
- (b) は、鍵の getter が fn の中で呼ばれるので、loop の外へ出すには generator が fn の中身を loop に展開する必要がある。Go では (a) に加えて 37% 速い。C++ では差が出なかった。
- C++ の encode を貯めて 1 度に write すると 40% 速い。ただし貯め場所の確保は C では malloc と free になり、error の道で漏れないように後始末が要る。EBM に「貯めてから書く」を足すのがよい。
- どれも小さな直しでは済まないので、今回は入れず、数だけ残す。入れる時は (a) と C++ の encode から。

### 9. 変更の量

| 段 | 変更 | 確かさ |
|---|---|---|
| A、`[n]u8` と `[..]u8` | ebmgen だけ。まとめて読み、fn を呼ぶ loop に直す。encode は 1 byte ずつ fn を通して書く。EBM に足す物は無い。nast は go と ts の 2 つ | 手で書いた同じ形が 3 言語で動いた。ebmgen だけで済む事は推測 |
| A、format の型の field | B と同じ | 推測 |
| B | memory の byte 列から読む入力が要る。EBM の sub range に「元になる byte 列」を足し、既定の visitor と、自分の code を持つ c、go、rust、llvm、wuffs、rmw を直す | 触る所は code を読んで数えた |
| C | B に加えて、src/core の構文と state | 推測 |

### 10. 今ある物

- `input.xor`: websocket.bgn を A に書き換え、nast から消す。残すと同じ事の書き方が 2 つになり、mask の有無が見えない。使うのは websocket.bgn と、その写しの test_cases.bgn、full_networks.bgn だけ。
- `input.skip`: 使うのは feature_test/regexp.bgn だけで、別の話。ここでは変えない。

## 先に直す事 (この案の採否に関わらず)

1. src2json は `input.nosuch(3)` も `input.nosuch = 3` も黙って通す。知らない名前を error にする。
2. subrange 以外の byte 列を渡す `input = raw` は、AST と文書にはあるが、動く生成器が無い。ebm2go は field の読み書きを黙って落とし、ebm2c は raw でなく今の入力から読む。他の 14 言語と nast は生成時に断る。意味が決まるまで ebmgen で error にする (この案とは別に進める)。

## 決めた事

どれも (推奨) と書いた方に決まった。

1. 書き方は `input.map(X)` 1 つで A から C を表すか (推奨)、種類ごとに名前を分けるか。
2. A の逆は 2 つ目の引数で必ず書かせ、無ければ encode を error にするか (推奨)、自分が逆とみなすか。
3. object には変換の後だけを残すか (推奨)。B と C は同じ byte 列に戻らない事がある、と認める事になる。
4. C は state で渡し、渡されなければ実行時の error にするか (推奨)、decode / encode の引数にするか。
5. 最初に作る範囲は、A と `input.xor` の置き換えと「先に直す事」の 2 点まででよいか (推奨)。B は H.264 か HPACK が要る時に次の段で。

## これは X を意味しない

- 圧縮や暗号を brgen が実装するという事ではない。C は渡す場所を決めるだけ。
- 逆の fn の正しさを保証しない。型と長さだけを見る。
- 複数の field や chunk にまたがる変換、後ろの byte に依る変換は扱わない。

## 代替案

- `input.xor` を EBM にも実装する: 一番小さい。失う物は、次の変換が来るたびに名前が増える事。
- 何も足さず、fn decode / encode に手で書く: 今でも動く (確かめた)。失う物は、format 全体を手で書く事になり、長さの検査なども自分で書く事。
