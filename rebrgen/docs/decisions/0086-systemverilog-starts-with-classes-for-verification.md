# ebm2systemverilog は検証用の class から始め、Verilator で試験する

## 日付

2027-01-02

## 状態

採用 (2027-01-02、operator の確認)。問いの答えは下の「問い」に。

## 判断

最初の ebm2systemverilog は、testbench で使う形 (検証用) を書く。format は `class`、可変長の配列は queue `T x[$]` (push_back で伸び、代入で写る)、
入力と出力は runtime の class `BgnReader` / `BgnWriter` (中に queue `byte unsigned data[$]`)、失敗は関数が返す `BgnError` の handle (成功は `null`)。
試験の道具は image にある Verilator 5.054 (`verilator --binary`)。Icarus Verilog 13.0 は、この形を通せない (下の表) ので使わない。
回路にできなくて良い。合成できる形 (固定長の format だけを `typedef struct packed` にする形) は、後で足せる別の mode として残し、今は作らない。
合成の道具 (yosys など) では何も試していない (image に無い)。

下の「確かめた」は `rebrgen/save/sv_probe/` の手書きの probe で、Verilator 5.054 と Icarus 13.0 で試した物。

## 最初の対象: 検証用か、合成できる形か

| | 検証用 (class、queue、動的配列) | 合成できる形 |
|---|---|---|
| 使う人 | testbench で packet を作る・読む人 (scoreboard、UVM の sequence) | 回路の中で header を読む人 |
| .bgn の範囲 | 全部 (可変長、再帰、union、fn) | 固定長の format だけ。可変長の配列、再帰、動的な memory は合成できない |
| EBM との距離 | 近い。EBM の順に読む code を、そのまま SV の function に書ける (他の言語と同じ) | 遠い。1 clock に 1 byte の状態機械 (ready/valid) に直す、別の変換が要る |
| 試験 | unictest をそのまま使える (入力の file を読み、encode して比べる) | 同じ unictest に載せるには testbench が要る |

検証用を先にする。他の言語と同じ EBM の流れで全部の .bgn を扱え、unictest の全件で確かめられる。
合成できる形のうち、固定長の header (IPv4、UDP、TCP の固定部) を `typedef struct packed` に写す形は小さく、両方の道具で動いた
(`h = 32'h45000054` で `version=4 ihl=5 total_length=84`)。これは後の別の mode の候補。

## 道具 (network 無しの環境)

| 道具 | 有無 | 結果 |
|---|---|---|
| Verilator 5.054 | image にある (`/usr/local/bin/verilator`) | class、継承と virtual、queue、動的配列 (`new[n](old)` も)、unpacked struct、`ref` 引数、`$sformatf`、`$fopen`/`$fgetc`/`$fwrite`、`$value$plusargs`、enum に名前の無い値 (`kind_t'(9)`) が全部動いた。1 つの小さい program の build (C++ の compile) に約 8〜10 秒、`obj_dir` は約 1 MB |
| Icarus Verilog 13.0 | image にある | 使えない。unpacked struct は `sorry: not supported`、function の引数は input だけ (`ref`/`inout` は error)、class の動的配列の `foreach` は error |
| yosys、slang、verible、sv2v | 無い | 合成できる形を試す時に yosys を image に足す (その時の ADR で) |

Verilator の注意 (確かめた): tagged union は `Unsupported`。`$fread` は動的配列に読めない (`$fgetc` の繰り返しで読む)。
`bit` (2 値) では 0 割りと 0 の剰余が 0、`longint` の最小値 ÷ -1 が 0、64 以上の shift が 0 になる。標準では x なので、
生成した code は他の言語と同じく先に調べて `BgnError` を返す。

## 型と値

| .bgn | SystemVerilog |
|---|---|
| 符号無し・符号付きの整数 | typedef `bgn_u<n>` = `bit [n-1:0]`、`bgn_i<n>` = `bit signed [n-1:0]` (u24 は `bit [23:0]`、幅そのまま)。cast は `bgn_u8'(x)`。2 値 (`bit`) にして x を持ち込まない |
| enum | `typedef enum bit [n-1:0]`。名前の無い値も持てる (確かめた。`name()` は空) |
| format | `class`。handle なので `=` は共有 (Julia と同じ)。深い写しの `copy()` はまだ生成しない (利用者が写す時は decode し直す) |
| 固定長の配列 | unpacked の `T x[N]` (値として写る。typedef `bgn_arr_<T>_<N>`) |
| 可変長の配列 | queue `T x[$]` (typedef `bgn_vec_<T>`)。動的配列は push_back が無く、読む時に長さが先に分からない物 (終わりまで読む配列) に向かない |
| format の union | tagged union が Verilator に無い。生成する class は全部 `BgnAny` (中身の無い virtual class) を継承し、union の field は `BgnAny` の handle (何も選ばれていない時は `null`)。member は `bgn_as_<Member>(u)` (`$cast`、違う member なら `null`) で取り出し、`bgn_new_<Member>()` で作る。`bgn_as_<Member>(u).x = v` も書ける (Verilator 5.054 で確かめた)。member の property の accessor は union を持つ format に移す (`<Member>_get_<name>`) |
| 共通の型がある値の union | その型 |
| 共通の型が無い値の union | 型ごとの箱の class `bgn_box_<型>` (`BgnAny` の子、field `v`) に入れ、field は `BgnAny`。入れる時は `bgn_box_<型>_of(x)`、読む時は `bgn_as_bgn_box_<型>(u).v` |
| property | getter `get_<name>()` を呼ぶ。SV の整数は `null` を持てないので、getter は pointer ではなく値を返し、property が無い時はその型の既定値 (class なら `null`)。IS_PRESENT は選ぶ側の field で調べる。値の getter には「無い」が無い: 無い事を知るには union の field が `null` か、どの腕か (`bgn_as_<Member>(u) != null`、ADR 0089 の HOLDS_ALTERNATIVE と同じ式) を見る |
| subrange | `BgnReader` に `bounded` (その先を入力が足しても変わらない範囲。終わりは short input でなく invalid) と `base` (入力の始めからの位置) を持たせ、`take(n)` と `sub(offset, n)` で範囲の reader を作る。出力は新しい `BgnWriter` に書き、長さを調べて外の writer に足す |
| 浮動小数 | f32 も f64 も `real`。Verilator 5.054 は `shortreal` を `real` として持ち、`$bitstoshortreal` は 32 bit を `real` の bit として読む (`3f800000` が 0.0、-0.0 == 0.0 が偽、NaN == NaN が真) ので、f32 の bit は runtime の `bgn_f32_to_real` / `bgn_real_to_f32` (最も近い値、同じ距離は偶数) で写す。f32 の計算の途中は丸めない。f16 はまだ無い |
| 自分を含む format | class の handle (無い事は `null`) |
| 入力、出力 | `BgnReader` (`data[$]` と `pos`) と `BgnWriter` (`data[$]`) の handle。`function BgnError decode(BgnReader r)`、`function BgnError encode(BgnWriter w)` |

SystemVerilog は宣言を block の文の前に書く (Verilator も途中の宣言を構文の誤りにする)。関数の局所変数は関数の始めに
まとめて宣言し、元の場所で最初の値を入れる (同じ名前・同じ型は 1 つの変数、同じ名前で違う型は生成の誤り)。
class の field と function は 1 つの名前空間 (Verilator は field と同じ名前の function を断る) なので、accessor は
`get_<name>` と `set_<name>`。.bgn の名前で `get_` か `set_` で始まる物 (`fn get_size()` と property `size` の getter が
同じ名前になる)、SystemVerilog の keyword、`bgn_` で始まる名前には `_` を足す。ASCII でない文字は ADR 0044 の既定 (`u<16 進>`) で
先に変わる (Verilator は ASCII の名前だけを取る。残った byte を `_x<hex>` にする処理は予備)。format の中に書いた format は、外の class の後の class。
file は 1 つの `package` (名前は .bgn の名前、`--package-name` で変える)。import する .bgn も同じ package に入る。

## 失敗の返し方

SV に例外は無い。`decode` と `encode` と fallible な fn は `BgnError` の handle を返し、成功は `null`。
値を返す fallible な fn は、値を最後の `output` 引数 `bgn_result` に入れる (`function BgnError half(bgn_u8 x, output bgn_u8 bgn_result)`)。生成した code は呼ぶたびに
`if (e != null) return e;` で伝える。`BgnError` は ADR 0074 の kind (`BGN_SHORT_INPUT` などの enum)、msg、path、offset、needed を持つ。
`$fatal` と `$error` は使わない (利用者の testbench が止まる)。

## 試験 (unictest)

source ごとに 1 回 build する。harness は 1 つの `module` で、format の名前を `+format=` で受けて dispatch する
(kotlin、swift の unictest と同じ形)。全 format を入れた build が失敗した時は、format ごとの build に戻る (1 つの format が
compile できない時に、その source の全部が落ちないように)。format ごとに build すると、1 つ約 10 秒 × 750 format で
CI に 1 時間の job が増えるため。

測った (2027-01-02、example の 15 個、144 入力、source 2 つずつ並べて):

| 設定 | CPU 秒 (user+sys) | 壁の秒 |
|---|---|---|
| `verilator -j 2` (既定、`UNICTEST_VERILATOR_JOBS`) | 314 | 163 |
| `-j 1` | 312 | 302 |
| `-j 2` と `OBJCACHE=ccache`、空の cache | 308 | 180 |
| 同じ物をもう一度 (cache にある) | 64 | 48 |

`-j 2` は CPU を増やさずに壁の時間を半分にする。ccache は 1 つの job の中では効かない (source ごとに生成した C++ が違い、
Verilator の runtime の部分は 1 回の build で 1 つの file にまとめられる)。同じ生成物を build し直す時だけ 5 分の 1 になるので、
CI の run をまたいで cache を持つ時の候補として残し、今は使わない。全件は約 3960 CPU 秒 (2348 入力) で、CI は 2 つの part に分ける。
option set の 2 つ目の候補は `-O3` (最適化で結果が変わらない事)。

## 代替案

- 合成できる形を先にする: 可変長と再帰を断ると、.bgn の多くが生成できず、unictest の大半が setup の失敗になる。
- Icarus でも動く小さい部分集合に書く (class を使わず、module の task と global の配列): 1 つの program に同じ format を 2 つ持てず、再帰を書けない。
- DPI で C (ebm2c) を呼ぶ: SV の code ではなくなる。既に ebm2c があるので、利用者はそれを使える。

## 問い (答えは operator、2027-01-02)

1. 最初を検証用にしてよいか。→ 良い。回路にできなくて良い。
2. 合成できる形 (固定長の format の `struct packed`) は、別の ADR で後にする、でよいか。→ 後で足せる別の mode として残し、今は作らない。
3. 名前: `ebm2systemverilog` か `ebm2sv` か。→ `ebm2systemverilog`。

## 引き渡しの段

固定長の整数 → 配列 → union → fn の順に、段ごとに commit する。
