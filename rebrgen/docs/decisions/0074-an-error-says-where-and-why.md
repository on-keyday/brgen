# 失敗の文は、.bgn の名前と元の条件で、どこで何が起きたかを言う

## 日付

2026-12-29

## 状態

案 (実装の前)。公開の error の文と型が変わるので、user の判断を待つ。

## 判断

生成した code の decode / encode の失敗は、次の 3 つを持つ。

1. **文**: `<format>.<field の道>: <何が起きたか>`。名前は .bgn に書いた名前で、`tmp383` のような内部の名前は出さない。検査の失敗は、元の条件の文 (`length <= 63`) と、分かる時は値と offset を言う。
2. **種類**: 「入力が足りない」「入力が誤り (検査・`error()`)」「encode できない値」「書く先が足りない」「未対応」の 5 つ。全ての言語で同じ分け方にする。
3. **言語の形**: 種類を、その言語で区別できる形にする (Go は sentinel と `errors.Is` / `errors.As`、Rust は enum、例外の言語は 1 つの例外 class の種類の field)。

文と種類は全ての言語で同じにし、ebmgen と共通の層で決める。言語ごとに決めるのは、型・例外と、値を文字列にする書き方だけにする。そのために、EBM の `ErrorReport` に種類と元の条件の文を足す。

## 動機

- 生成した code で 4 つのアプリを作ったところ、4 つとも「error から原因が分からない」を困った事の上位に挙げた。今の文の例 (Go、example/dns.bgn):
  - `Assertion failed`: どの format の、どの条件かが無い (`DomainName.encode` の `total <= 255` と `PureLabel` の `length <= 63` が同じ文になる)。
  - `not enough data to read for field "tmp248"`: 1 bit の flag の群 (名前の無い composite field) の内部の名前が出る。
  - `not enough data to read for field "DNSLabel::tmp383::Label"`: union の holder の内部の名前が道に入る。
- 利用者が「足りないのか、誤りなのか」を区別できない。TCP の stream や、途中まで届いた入力を扱うアプリは、「もっと読めば decode できる」かを知りたい。今の Go の slice の API は全部ただの文字列で、区別する手段が無い (下の表)。
- 文がどこで作られるかが、言語によってばらばら。`Assertion failed`、`X is not present`、`X does not fit in N bits` は ebmgen が作るので全言語で同じ。`not enough data`、size mismatch、`invalid union type` は言語ごとに書いている。同じ .bgn から同じ意味の error を出す (write once generate any language code) なら、文は 1 か所で作る。

## 具体例

### 1. 文の形

| 起きた事 | 今 (Go) | 案 |
| --- | --- | --- |
| label の途中で入力が終わる | `not enough data to read for field "DNSLabel::tmp383::Label"` | `DNSLabel.label: input ends: 3 bytes needed at offset 13, 1 left` |
| header が 3 byte しかない | `not enough data to read for field "tmp248"` | `DNSHeader.response..return_code: input ends: 2 bytes needed at offset 2, 1 left` |
| format の検査 | `Assertion failed` | `PureLabel.length: check failed: length <= 63 (length = 70)` |
| fn の中の検査 | `Assertion failed` | `DomainName.encode: check failed: total <= 255 (total = 256)` |
| `error("unexpected label")` | `unexpected label` | `DNSLabel: unexpected label (prefix = 1)` |
| union に member が無い | `len is not present` | `DNSLabel.len: not present (prefix = 3)` |
| 値が bit に入らない | `prefix does not fit in 2 bits` | `DNSLabel.prefix: 4 does not fit in 2 bits` |
| 数の field と配列が合わない | `size mismatch when writing field "DNSMessage::Questions": expected 0, got 1` | `DNSMessage.questions: 1 elements but query_count = 0` |
| 書く先が足りない | `not enough space to reserve data for field "DNSHeader::QueryCount"` | `DNSHeader.query_count: output full: 2 bytes needed at offset 4, 1 left` |

規則:

- **道**: format の名前、`.`、field の名前を .bgn に書いた形 (snake_case) で並べる。言語の名前 (`QueryCount`) でなく .bgn の名前にする。全ての言語で同じ文になり、.bgn を見て探せる。
- **名前の無い物の呼び方**:
  - bit の群 (composite field): 最初と最後の member を `..` で繋ぐ (`response..return_code`)。member が 1 つならその名前。
  - union の holder: 道に入れない。case の中の field は、その名前で呼ぶ (`DNSLabel.label`)。同じ名前が 2 つの case にある時は、case の条件を付ける (`DNSLabel[prefix == 0].len`)。
  - format の中の無名の検査: 検査が最後に名前を使う field の後ろに付ける (`PureLabel.length`)。名前を使わない検査は format の名前だけ。
  - fn の中: `<format>.<fn>` (`DomainName.encode`)。format の外の fn は fn の名前。
  - 配列の要素: 呼び出し元が要素の番号を足す (`DNSMessage.answers[2].name`)。下の format の error を上の format が包む時に足す (Go なら `fmt.Errorf` の `%w`)。これは 2 段目で、最初は無くてよい。
- **元の条件の文**: ebmgen が .bgn の source から切り出す。今の EBM の `debug_info` は file の名前と位置 (start / end) しか持たず、source の文が無い。生成器が file を読み直すのは web では使えないので、ebmgen が `ErrorReport` に文を入れる。
- **値**: 条件が名前を使う field と変数の値を `(名前 = 値)` で足す。整数と bool だけ。配列や struct は出さない。今の `ErrorReport.arguments` (式の並び) をこれに使う。
- **offset**: decode では、失敗した field を読み始めた位置。encode では、書こうとした位置。分からない言語・API では書かない。

### 2. Go: 今の振る舞いの表 (int-1229c、example/dns.bgn、websocket.bgn、elf.bgn)

| 起きた事 | slice の API (`Decode`、`DecodeSlice`) | reader の API (`Read`) | 区別できるか |
| --- | --- | --- | --- |
| 1 byte も無い | `not enough data to read for field "X"` | `io.EOF` (何も読んでいない時だけ) | Read だけ (`err == io.EOF`) |
| 途中で終わる | `not enough data to read for field "X"` | `io.ErrUnexpectedEOF`。Seeker があり長さが残りより長い時は `Too large length requested: %d < %d` | Read は大体できる。slice はできない |
| subrange が入力の外 | `subrange out of the input: ...` | 同じ | できない |
| subrange の中が余る / 足りない | `subrange length mismatch: expected %d, but remains %d` | 同じ | できない |
| `.bgn` の検査 | `Assertion failed` | 同じ | できない |
| `error("...")` | その文 | 同じ | できない |
| union に member が無い (encode) | `X is not present`、`invalid union type for encoding` | (`Write`) 同じ | できない |
| 値が bit に入らない | `X does not fit in N bits`、`length out of range for field "X": %d` | 同じ | できない |
| 数の field と配列が合わない | `size mismatch when writing field "X": expected %d, got %d` | 同じ | できない |
| 書く先が足りない | `not enough space to reserve data for field "X"` / `... to write for field "X"` | io.Writer の error | できない |
| まだ書けない形 | `X: a subrange with an offset cannot be written yet` | 同じ | できない |
| 後ろに余りがある (`DecodeExact`) | `expect no remaining bytes but got %d bytes` | - | できない |

例: 3 つの .bgn の Go で、`not enough data` が 107 か所、`Assertion failed` が 90 か所、`invalid union type for encoding` が 88 か所ある。全部 `errors.New` / `fmt.Errorf` で、公開された sentinel も型も無い。

### 3. Go の形

各生成 file (package) に次を出す。

```go
// ErrorKind is what went wrong.
type ErrorKind uint8

const (
    KindShortInput  ErrorKind = iota + 1 // the input ended: more bytes may make it decode
    KindInvalid                          // a check of the .bgn, or error(), failed
    KindValue                            // encode: a value does not fit, a count does not match, a case is not there
    KindShortOutput                      // encode: the buffer is full
    KindUnsupported                      // the generated code cannot do it yet
)

var (
    ErrShortInput  = errors.New("input too short")
    ErrInvalid     = errors.New("invalid input")
    ErrValue       = errors.New("value cannot be encoded")
    ErrShortOutput = errors.New("output buffer too short")
    ErrUnsupported = errors.New("not supported")
)

// Error is every error of the generated code.
type Error struct {
    Kind   ErrorKind
    Path   string // DNSLabel.label (names of the .bgn)
    Check  string // length <= 63, or the text of error(); empty if none
    Values string // (length = 70); empty if none
    Offset int64  // -1: unknown
    Need, Left int64 // KindShortInput / KindShortOutput
    Err    error  // the error it wraps (io errors, the error of an inner format)
}

func (e *Error) Error() string        // the text of section 1
func (e *Error) Unwrap() error        { return e.Err }
func (e *Error) Is(target error) bool // ErrShortInput for KindShortInput, and so on
```

- 使い方: `errors.Is(err, dnsmsg.ErrShortInput)` で「足りない」、`errors.As(err, &e)` で道や offset。
- reader の API は今の約束を変えない。何も読む前に終わった時は、今までどおり包まない `io.EOF` を返す (stream の終わりの判定に `err == io.EOF` が使われる)。途中で終わった時は `Kind = KindShortInput`、`Err = io.ErrUnexpectedEOF` の `*Error` を返す。`errors.Is(err, io.ErrUnexpectedEOF)` は今までどおり true になる。
- 「足りない」をどう定めるか (subrange の中で足りない時は「足りない」か「誤り」か) は、6f79b469 が Rust を起点に調べている。その定めを待たずに型は作れるように、`Is` の判断を `Kind` からする 1 か所にまとめる。定めが決まったら、subrange の中の不足に付ける Kind を変えるだけにする。
- 名前: `Error`、`ErrorKind`、`Err*` は生成した package の公開名になる。.bgn の format に同じ名前があれば衝突する。ADR 0044 の名前の決まり (内部の名前を公開しない) に従い、衝突の時は `BgnError` にする。2 つの生成 file を 1 つの package に置く事は今もできない (同じ型を 2 回書く) ので、共通の package に出す事は別の判断にする。

### 4. 全部の言語で同じにする所と、言語ごとの所

| 同じにする (ebmgen と共通の層) | 言語ごと (`ebm2<lang>`) |
| --- | --- |
| 種類 (5 つ) と、どの失敗がどの種類か | error の型、例外の class、enum の形 |
| 道の作り方 (名前の無い物の規則を含む) | 値を文字列にする書き方 (printf、format 文字列) |
| 元の条件の文 | offset を持てるか (API による) |
| どの値を出すか | 文を持つか (下の C / LLVM) |

EBM に足す物:

- `ErrorReport` に `kind` (上の 5 つ)、`check_text` (元の条件の文か `error()` の文)、`related_field` (道を作る field か composite か format) を足す。`arguments` は値に使う。
- `READ_DATA` と `LENGTH_CHECK` と `INIT_CHECK` は、もう field を持つ。言語が自分で書いている「足りない」「size mismatch」「union に無い」の文は、共通の層の 1 つの関数 (`error_text(ctx, site)`) から作る。言語は値の書き方だけを knob で渡す。
- 共有の `Visitor` の knob だけでは足りない。元の条件の文は ebmgen にしか無く (generator は source を持たない)、種類は ebmgen が `ERROR_REPORT` を作る時にしか分からない (`assert_statement_body` が `IF(!cond){ERROR_REPORT}` に下げた後では、検査と guard と長さの検査の区別が消える)。

言語の形 (今、調べた事):

- 型・enum で分けられる: Go (上の形)、Rust (`Error` enum に `ShortInput` などを足す。今は `DecodeError(_, io::Error)` の UnexpectedEof が「足りない」)、Zig (error set の名前を 5 つに)、C++ (`futils::error::Error` の category でなく、種類を持つ error を足す)。
- 例外の言語 (Java、C#、Kotlin、Swift、Dart、Scala、TS、PHP): 今の 1 つの class (`BgnError` など) に `kind` の field を足す。class を増やさない (cross_language の driver が class で「生成 code の検査か、落ちたか」を分けている)。
- Python と Ruby: 今「足りない」は `EOFError`、他は `Exception` / `RuntimeError`。この分け方は残し、文を変える。
- C と LLVM: 下で分ける。

### 5. C / C++ / LLVM: 文の大きさの逃げ道

測った (clang -Os、int-1229c の生成物、`.o` の大きさ):

| .bgn | 文のある所 | C `.text` | C `.rodata` | 文を消した時 `.text` / `.rodata` | C++ の文の byte 数 (重複を除く) |
| --- | --- | --- | --- | --- | --- |
| dns | 56 | 8648 | 5174 | 6562 / 39 | 2237 |
| websocket | 26 | 2710 | 1556 | 2144 / 8 | 698 |
| elf | 86 | 28119 | 15620 | 24206 / 36 | 6589 |

(「文を消した時」は、今もある `EBM_EMIT_ERROR` を空に定義した時。)

- C では、今でも文が `.rodata` のほぼ全部で、object の約 3 割 (dns で 13.8 KB 中 5.2 KB)。今の文は helper が `field_str ": Not enough space ..."` と field ごとに繋ぐので、所 1 つあたり約 90 byte になる。
- 案: C は文を「種類の文 (共有、5 つ)」と「道と条件の文 (所ごと)」に分け、所ごとの方は表 1 つに置く。値は文字列にせず、error の struct (種類、所の番号、offset、値) で返し、文にするのは利用者の側の関数にする (C で snprintf を生成 code に入れない)。
  - 既定: 文を持つ (今と同じ)。`EBM_NO_ERROR_TEXT` を定義すると、所ごとの表を消し、所の番号だけにする。
  - 案の大きさの見積もり: 所ごとの文を道と条件で平均 40 byte とすると、dns で 56 × 40 ≈ 2.2 KB。今の 5.2 KB より小さくなる (field ごとの繋ぎを止めるため)。測るのは実装の後。
- LLVM: 今は `ret i32 -1` だけで、文は IR の comment にしか無い。C と同じ struct と表を、global の定数で持つ。既定は表を持たない (LLVM の利用者は大きさを気にする)。flag で持たせる。
- C++: `futils::error::Error` は文を持つ。既定は文を持つ。

## これは X を意味しない

- 文を固定の API にする事ではない。文は人が読む物で、版で変わりうる。プログラムが分けるのは種類 (と Go の `Path` などの field) でする。試験で文を比べない (今も比べていない)。
- 「足りない」の定め (subrange の中をどう見るか) は、ここで決めない。6f79b469 の調べを待つ。この ADR は、定めを後から入れられる形だけ決める。
- 配列の要素の番号を全部の言語で出す事は、最初の段では決めない。
- 生成 code を 2 つ 1 つの package に置けるようにする事ではない (別の問題)。

## 試験への影響

- unictest: 文を比べていない。`UNICTEST_ERROR: <phase>: <reason>` の reason は出力から 1 行拾うだけ (`script/unictest_report.py`)。文が変わると reason が読みやすくなるだけで、合否は変わらない。合否は exit code (decode の失敗は 10) と `inputs.json` の `failure_case` で決まる。
- cross_language: 「decode できたか / 拒んだか」と「落ちたか (`c`)」だけを比べ、文は表示するだけ (`run.py` の compare、README)。ただし「落ちたか」は例外の class で決めている (`driver.py` の `type(e) is Exception`、`driver.rb` の `instance_of?(RuntimeError)`、Java / C# の `BgnError`)。Python や Ruby で例外の class を変えると、検査の失敗が「落ちた」と見なされる。だから class は変えず、種類は field にする。
- 種類を足したら、cross_language の driver の JSON に `k` (種類) を足し、言語の間で種類が同じかを比べられる。これは実装の後の段。
- cross_language の nast の driver (`drivers/driver_nast.ts`) は、文が `^\w+(::\w+)*: ` で始まるかで検査の失敗を見分けている。nast は別の生成器だが、同じ文の形にするなら、この正規表現を `.` の道に合わせて変える。

## 代替案

- **言語ごとに文を良くする**: 今のやり方の延長。言語の数だけ同じ判断を書き、文がずれる。却下。
- **generator が EBM の式を .bgn の形で書き直して条件の文にする**: EBM の式は cast などが足された後なので、元の文と違う物になる。source の文を ebmgen で切り出す方が正しい。
- **例外の class を種類ごとに増やす**: Java などでは自然だが、cross_language の「落ちたか」の判断と、Python / Ruby の既存の class の使い方を壊す。field にする。
- **C で値も文字列にする**: snprintf と buffer が生成 code に入り、大きさと「どこに書くか」の問題が出る。struct で返す。
