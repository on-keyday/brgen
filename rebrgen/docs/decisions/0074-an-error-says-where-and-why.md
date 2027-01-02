# 失敗の文は、.bgn の名前と元の条件で、どこで何が起きたかを言う

## 日付

2026-12-29

## 状態

決定 (2026-12-29、user が承認)。Rust と Zig の種類、Lua の table は 2027-01-02 に承認。

## 判断

生成した code の decode / encode の失敗は、次の 3 つを持つ。

1. **文**: `<format>.<field の道>: <何が起きたか>`。名前は .bgn に書いた名前で、`tmp383` のような内部の名前は出さない。検査の失敗は、元の条件の文 (`length <= 63`) と、分かる時は値と offset を言う。
2. **種類**: 「入力が足りない」「入力が誤り (検査・`error()`)」「encode できない値」「書く先が足りない」「未対応」の 5 つ。全ての言語で同じ分け方にする。
3. **言語の形**: 種類を、その言語で区別できる形にする。1 つの package に生成 file を何個でも置ける今の使い方を壊さない。Go は公開の型を出さず、標準の sentinel (`io.ErrUnexpectedEOF` など) を包み、細かい情報は method で取る (3 の案 d)。Rust は enum、例外の言語は今の 1 つの例外 class に種類の field を足す。C は今の `set_last_error` の型を残す。

encode の外に出る時、fn の中の検査の失敗は「encode できない値」(VALUE)。encode を呼ぶ人には「この値は encode できない」が意味だから。Go と C はまだ INVALID のまま (直す予定)。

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

| 起きた事 | 前 (Go、int-1229c) | 今 (Go、example/dns.bgn) |
| --- | --- | --- |
| label の途中で入力が終わる | `not enough data to read for field "DNSLabel::tmp383::Label"` | `DNSLabel.label: input ends: 3 bytes needed, 1 left` |
| header が 3 byte しかない | `not enough data to read for field "tmp248"` | `DNSHeader.recursion_available..return_code: input ends: 1 byte needed, 0 left` (読み終わらない 2 つ目の bit の群) |
| format の検査 | `Assertion failed` | `PureLabel.length: check failed: length <= 63` |
| fn の中の検査 | `Assertion failed` | `DomainName.encode: check failed: total <= 255` |
| `error("unexpected label")` | `unexpected label` | `DNSLabel.decode: unexpected label` (encode では `DNSLabel.encode: ...`) |
| union に member が無い | `len is not present` | `DNSLabel.len: not present` (DomainName の中の検査。dns では DNSLabel 自身の decode / encode が先に失敗するので、入力からは出ない) |
| union が条件と別の case を持つ (encode) | `invalid union type for encoding` | `DNSLabel: the union holds another case than its condition chooses` |
| 値が bit に入らない | `prefix does not fit in 2 bits` | `DNSLabel.prefix: does not fit in 2 bits` |
| 数の field と配列が合わない | `size mismatch when writing field "DNSMessage::Questions": expected 0, got 1` | `DNSMessage.questions: 1 elements, but the length is 0` |
| 書く先が足りない | `not enough space to reserve data for field "DNSHeader::QueryCount"` | `DNSHeader.query_count: output full` |

offset (`at offset 13`) と値 (`(prefix = 1)`、`4 does not fit`) は、まだ文に出ない。Go の `BgnOffset()` も今は常に -1 を返す (値を入れる所がまだ無い)。下の規則の「値」と「offset」は、これから足す形。

規則:

- **道**: format の名前、`.`、field の名前を .bgn に書いた形 (snake_case) で並べる。言語の名前 (`QueryCount`) でなく .bgn の名前にする。全ての言語で同じ文になり、.bgn を見て探せる。
- **名前の無い物の呼び方**:
  - bit の群 (composite field): 最初と最後の member を `..` で繋ぐ (`response..return_code`)。member が 1 つならその名前。
  - union の holder: 道に入れない。case の中の field は、その名前で呼ぶ (`DNSLabel.label`)。同じ名前が 2 つの case にある時は、case の条件を付ける (`DNSLabel[prefix == 0].len`)。
  - format の中の無名の検査: 検査が最後に名前を使う field の後ろに付ける (`PureLabel.length`)。名前を使わない検査は format の名前だけ。
  - fn の中: `<format>.<fn>` (`DomainName.encode`)。format の外の fn は fn の名前。
  - 配列の要素: 呼び出し元が要素の番号を足す (`DNSMessage.answers[2].name`)。下の format の error を上の format が包む時に足す (Go なら `fmt.Errorf` の `%w`)。これは 2 段目で、最初は無くてよい。
- **元の条件の文**: ebmgen が brgen の AST から書き戻す (`brgen::ast::tool::source_text`)。今の EBM の `debug_info` は file の名前と位置しか持たず、generator は source を持たないので、ebmgen が `ErrorReport.check_text` に文を入れる。file から切り出さないのは、web では ebmgen の入力が JSON AST で、.bgn の file が無いため。AST から書くので、web でも同じ文になる。
  - 長い・複数行・comment の入った条件: AST から書くので comment と改行は入らず、二項演算子の前後は空白 1 つになる。括弧は書いた通りに残る。80 byte を超えたら、77 byte (UTF-8 の文字の境で切る) と `...` にする。
  - AST の道具が書き戻せない部分 (文字列、`?:`、match など) は `...` になる。全体が `...` の時は `check_text` を空 (null) にし、文は道と種類だけにする。
  - 文を加えると、EBM の id と、それから作る名前 (`tmpNNN`) の番号が変わる (`related_field` で参照の数が変わるのも同じ)。番号以外が変わらない事を、番号を出た順に振り直した比べで確かめる。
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

### 3. Go の形: 型の名前を出さない (案 d)

前提: 1 つの package (directory) に、別々の .bgn から作った生成 file を何個でも置ける。int-1229c で dns、websocket、elf、pcap の 4 つを `--package=two` で同じ directory に置いて `go build` が通る。重なるのは、同じ format を import で両方が含む時 (dns.bgn と dnssec.bgn) と、決まった名前の helper (`brgenF16ToFloat32`、`brgenWholeBytes`) を 2 つの file が両方使う時だけ。だから、各 file が `Error` / `ErrorKind` / `Err*` のような決まった名前を出すと、今できている事が壊れる。

候補の損得:

| 案 | 形 | 良い所 | 悪い所 |
| --- | --- | --- | --- |
| (a) 共通の型を別の file に 1 度だけ出す | `--error-types=inline\|separate\|omit`。separate は `bgn_errors.go` を 1 つ書き、他の file は omit で作る | 型が 1 つで、`errors.As(err, &e)` が package の中の全 file で効く | 既定が決められない。inline を既定にすると 2 つ目の file で重なる。omit を既定にすると 1 つだけの人が型の file を作る手順を知る必要がある。build の script が file ごとに option を変える |
| (b) 公開の小さい Go module に置いて import | `import "github.com/on-keyday/brgen/runtime/go/bgnerr"` | 型が 1 つで、package を越えても同じ型。重なりが無い | 生成 code が標準 library だけで済まなくなる (今の売り)。module の版と生成器の版がずれる。web の playground で使う時に module の取得が要る |
| (c) 生成 file ごとに名前を変える | `DNSMessageError`、`WebSocketFrameError` (最初の format の名前から) | 重ならない。型で `errors.As` できる | 公開名が file の数だけ増え、利用者はどの型かを知る必要がある。2 つの file の error を同じ code で扱えない。format の名前が変わると型の名前も変わる |
| (d) 公開の型を出さない | 種類は標準の sentinel を `%w` で包む。細かい情報は interface の method で取る | 公開名が増えない。重ならない (下の工夫)。標準 library だけ。file が何個でも同じ code で扱える | 「誤り」と「encode できない値」には標準の sentinel が無いので、method で見る。型の field を直接見られない |

**勧める: (d)**。

(d) の形:

- 「足りない」: `io.ErrUnexpectedEOF` を包む (`fmt.Errorf("DNSLabel.label: input ends: ...: %w", io.ErrUnexpectedEOF)`)。今の reader の API と同じ sentinel で、slice の API もこれにそろえる。`errors.Is(err, io.ErrUnexpectedEOF)` で見る。何も読む前に終わった reader の API は、今までどおり包まない `io.EOF` を返す (stream の終わりの判定に `err == io.EOF` が使われる)。
- 「書く先が足りない」: `io.ErrShortBuffer` (標準) を包む。
- 「未対応」: `errors.ErrUnsupported` (Go 1.21 からの標準) を包む。
- 「誤り」と「encode できない値」: 標準の sentinel が無い。生成 code は、非公開の型を file ごとに 1 つ出す。名前は file の中で最初の format の名前から作り (`errorOfDNSMessage`)、同じ package の中で重ならない (format の名前は package の中で重なるともう compile できないので、同じ前提に乗る)。この型は次の method を持つ:

  ```go
  func (e *errorOfDNSMessage) Error() string        // the text of section 1
  func (e *errorOfDNSMessage) Unwrap() error        // io.ErrUnexpectedEOF, io.ErrShortBuffer, ... or the error of an inner format
  func (e *errorOfDNSMessage) BgnKind() string      // "short-input", "invalid", "value", "short-output", "unsupported"
  func (e *errorOfDNSMessage) BgnPath() string      // DNSLabel.label (names of the .bgn)
  func (e *errorOfDNSMessage) BgnCheck() string     // length <= 63, the text of error(), or ""
  func (e *errorOfDNSMessage) BgnOffset() int64     // -1: unknown
  ```

  利用者は自分で interface を書いて `errors.As` する。Go は構造で型を合わせるので、生成 file が何個あっても 1 つの interface で済む:

  ```go
  var be interface{ BgnKind() string; BgnPath() string }
  if errors.As(err, &be) && be.BgnKind() == "invalid" { ... }
  if errors.Is(err, io.ErrUnexpectedEOF) { /* read more */ }
  ```

- 「足りない」の定めは下の「範囲の中の不足は…」の節。Go の読む所は常に「足りない」を作り (`short_input_kind`、ebm2go の includes.hpp)、範囲の境目でその中から返った error を変える:
  - 型の method `BgnInvalidIfShort() bool`: 「足りない」を「誤り」にし、包んだ `io.ErrUnexpectedEOF` を外す (文、道、offset は残る。変えた後は `errors.Is(err, io.ErrUnexpectedEOF)` が偽)。公開の method なので、import した別の package の format の error も `errors.As` で取り出して変えられる。
  - 変えるのは、終わりの決まった範囲を出る所だけ (`Statement_SUB_BYTE_RANGE`)。範囲の中の読みを関数 1 つで囲み、そこから返った error に使う。`io.LimitedReader` の範囲は、残り `N` が 0 より大きければ入力の方が先に終わったので、変えない。範囲の byte そのものが無い error は囲みの外にあるので、その範囲では変わらない。それを囲む外側の範囲の終わりも決まっていれば、そこで「誤り」になる。`subrange(n, off)` の外れは、file ごとでない helper (`brgenWholeBytes`) が型の無い `fmt.Errorf("...: %w", io.ErrUnexpectedEOF)` で返すので、どの範囲でも変わらない。入力全体の終わりまでの範囲 (`subrange(.., off)`) の中の「足りない」は、出る所で `wholeInputErrorOfX` に包む。その `BgnInvalidIfShort` は何もしないので、外側の範囲でも変わらない。
  - file ごとの関数: `newErrorOfX` (作る)、`shortOfX` (reader の `io.ErrUnexpectedEOF` を道つきの「足りない」にする。何も読む前の `io.EOF` はそのまま)、`invalidIfShortOfX` (境目で使う `errors.As` + `BgnInvalidIfShort`)。
- 試験: `test/go_errors/run.py` (CI の checks の generate)。dns、websocket、elf、pcap を 1 つの package に置き、利用者の interface 1 つで種類、道、条件、文、`errors.Is` を見る。
- 決まった名前の helper (`brgenF16ToFloat32` など) が 2 つの file で重なる今の穴は、この ADR の外だが、同じ工夫 (file ごとの名前) で直せる。

他の言語 (1 行ずつ、今の状態は読んだ限り):

- C: 全部の生成 file が `#ifndef EBM_C_HELPERS` の中に helper を置き、2 回目は飛ばす。error の struct と種類の定数も同じ guard の中に置けば (a) の形が既定で効く。
- C++ (header): C と同じく `#ifndef` の guard で 1 度だけ定義する。namespace を file ごとに分ける今の作業 (725964c2d) と合わせるなら、共通の型は固定の namespace (`brgen::rt`) に置く。
- Swift: 今も各 file が `public struct BgnError` を出す (runtime.hpp)。同じ module に 2 つ置くと重なるはず (未確認)。protocol `BgnErrorInfo` を利用者が書けない (protocol を満たす宣言が型の側に要る) ので、(d) は使えない。(a) (runtime の file を 1 つ) を勧める。
- Kotlin: 各 file が `BgnException` を出す。同じ package に 2 つ置くと重なる。Swift と同じく (a)。
- Rust: 生成 file は mod ごとに名前が分かれるので重ならない。ただし mod ごとに別の型になる。trait `BgnError` を共通の crate に置くか (b)、mod ごとの enum のままにする。
- Dart: file が library なので、名前は import した側で `as` を付ければ分けられる。重なりは小さい。
- Java、C#、Scala: 生成 code を `BgnGenerated` という決まった名前の class にまとめている (driver が `BgnGenerated.BgnError` を見る)。2 つの file を同じ package に置くと、error の型より前に class の名前で重なるはず (未確認)。種類は今の `BgnError` に field で足す。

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
- 共有の `Visitor` の knob だけでは足りない。元の条件の文は ebmgen にしか無く (generator は brgen の AST を持たない)、種類は ebmgen が `ERROR_REPORT` を作る時にしか分からない (`assert_statement_body` が `IF(!cond){ERROR_REPORT}` に下げた後では、検査と guard と長さの検査の区別が消える)。

言語の形 (今、調べた事):

- 型・enum で分けられる: Go (上の形)、Rust (`Error` enum に `ShortInput` などを足す。今は `DecodeError(_, io::Error)` の UnexpectedEof が「足りない」)、Zig (error set の名前を 5 つに)、C++ (`futils::error::Error` の category でなく、種類を持つ error を足す)。
- 例外の言語 (Java、C#、Kotlin、Swift、Dart、Scala、TS、PHP): 今の 1 つの class (`BgnError` など) に `kind` の field を足す。class を増やさない (cross_language の driver が class で「生成 code の検査か、落ちたか」を分けている)。
  - Java: `BgnError` に `kind()`、`path()`、`offset()`、`needed()`。offset は一番外の入力の先頭から数える。`input = data` の中も、
    data を読んだ位置から数える。検査の失敗では、その前の最後の読み取りの始まり。encode では -1 (分からない)。文の最後に
    `(at offset N)` を付ける。種類と位置は、範囲の境目と decode / encode の出口の `catch` で決める。
  - Kotlin (`BgnException` の `kind`、`path`、`offset`、`needed`)、Scala (`BgnError` の同じ名前、種類は `BgnErrorKind`)、C# (`Kind`、`Path`、
    `Offset`、`Needed`、種類は `BgnErrorKind`): Java と同じ。同じ入力に同じ種類・位置・文を返す (`test/exception_errors`)。
- Python と Ruby: 「足りない」は `EOFError`、他は `Exception` / `RuntimeError` という前からの分け方を、継承で残す。どちらも属性 `kind` (文字列、`"SHORT_INPUT"` など)、`path`、`offset`、`needed` を持つ。種類・path・不足の数・文は Java と同じ (`test/exception_errors`)。
  - Python: `BgnError(Exception)` と、種類が SHORT_INPUT の時だけ `BgnShortInput(BgnError, EOFError)`。file ごとに別の class になるので、複数の file の誤りをまとめて受けるなら `EOFError` / `Exception` か、それぞれの `BgnError` を書く。
  - Ruby: module `BgnError` を、`BgnFailure < RuntimeError` と `BgnShortInput < EOFError` が include する。`rescue BgnError` で両方を受ける。
  - `offset` は、渡された stream の中の位置 (`tell` / `pos`)。decode を始めた所からではない。読み取りの不足では読み始めの位置、検査の失敗ではその時の stream の位置 (Java は最後の読み取りの始まり。stream はそれを覚えていない)。範囲と `input = data` の中は外の stream の位置に直す。出せない時 (位置の無い stream、stream から読んだのでない data) と encode では `None` / `nil`。位置は失敗した時だけ調べる。
  - 前から変わる所: 範囲の長さの不一致と union の不一致は、Python では `AssertionError` だった (今は `BgnError`)。配列の後の field が足りない時は `Exception` / `RuntimeError` だった (今は `BgnShortInput` = `EOFError`)。Ruby で `rescue RuntimeError` だけの program は、後の方を受けられなくなる。負の長さと 2^63 以上の長さは、`EOFError` から INVALID (`BgnError` / `BgnFailure`) になった。
- Ada: `Bgn.Error` の `Needed` は、この言語だけ意味が違い、要る byte 数 (`Left` の残り + 不足)。他の言語の `needed` は不足している byte 数。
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
- 案: C は文を「種類の文 (共有、5 つ)」と「道と条件の文 (所ごと)」に分け、所ごとの方は表 1 つに置く (C の生成 code の中では、値を文字列にする snprintf を使わない)。
  - 既定: 文を持つ (今と同じ)。`EBM_NO_ERROR_TEXT` を定義すると、所ごとの表を消す。
  - 案の大きさの見積もり: 所ごとの文を道と条件で平均 40 byte とすると、dns で 56 × 40 ≈ 2.2 KB。今の 5.2 KB より小さくなる (field ごとの繋ぎを止めるため)。測るのは実装の後。
- C の handler は今の型を残し、足すだけにする。

  before (今):

  ```c
  #define EBM_EMIT_ERROR(msg) do { if (input->set_last_error) input->set_last_error(msg); } while(0)
  #define LAST_ERROR_HANDLER void(*set_last_error)(const char* msg)   /* a member of the input structs */
  ```

  after (案):

  ```c
  struct EbmError {            /* in the EBM_C_HELPERS guard: defined once for all the generated files */
      int kind;                /* EBM_ERROR_SHORT_INPUT, EBM_ERROR_INVALID, ... */
      const char* text;        /* "DNSLabel.label: input ends" ("" with EBM_NO_ERROR_TEXT) */
      size_t offset;           /* (size_t)-1: unknown */
      uint64_t value;          /* the value of the check, if any */
  };
  /* called at each failure; by default it gives the text to set_last_error as before */
  #ifndef EBM_EMIT_ERROR_INFO
  #define EBM_EMIT_ERROR_INFO(info) EBM_EMIT_ERROR((info)->text)
  #endif
  ```

  - `set_last_error` の型 (`void(*)(const char*)`) も、input の struct の member も変えない。今の利用者の code はそのまま compile でき、文が良くなるだけ。
  - 種類や offset が欲しい利用者は、生成 file を include する前に `EBM_EMIT_ERROR_INFO(info)` を定義し、struct を受け取る。今の `EBM_EMIT_ERROR` を上書きしている利用者も、そのまま動く。
  - input の struct に handler の member を足す形 (`void(*set_last_error_info)(const struct EbmError*)`) は採らない。member を足すと、struct の大きさが変わり、`{0}` 以外の位置での初期化をしている利用者の code が変わる。macro なら struct は変わらない。
- C の実装 (gen/errors-0074-c):
  - 種類は `EBM_ERROR_UNSPECIFIED` (0) と上の 5 つ (`EBM_ERROR_SHORT_INPUT` = 1 〜 `EBM_ERROR_UNSUPPORTED` = 5)。`DecoderInput.append` が無い、再帰の format の領域が取れない、のような利用者の準備の誤りは UNSPECIFIED。
  - 所ごとの文は表でなく、所ごとの文字列 literal にした。`EBM_NO_ERROR_TEXT` は `EBM_ERROR_TEXT(text)` を `""` にするので、literal は全部消える。表は所ごとに pointer 1 つ (8 byte) と relocation が増え、同じ文の literal は compiler がまとめるので、literal の方が小さい。
  - 下の format の decode / encode が失敗した後、上の format は文を出さない (今までの `Error on handling field X` を止めた)。C は文を繋げないので、外の文を出すと、内の良い文 (どの field の、何が) を上書きする。道に要素の番号や外の field を足すのは 2 段目。
  - `value` が入るのは 3 つの場合だけ: 入力が足りない (要る byte 数)、書く先が足りない (要る byte 数)、要素の数が長さの field と合わない encode (持っている要素の数)。検査の値は、`ErrorReport.arguments` が空なので 0。`offset` は読み書きの所 (読み始め / 書き始めの位置) だけで、他は `(size_t)-1`。
  - 書く先が足りない文に毎回付けていた ` (grow needs EBM_C_ENCODER_GROW)` は止めた (所ごとに 34 byte)。`EBM_ERROR_SHORT_OUTPUT` の comment に書いた。
  - 測った (clang -Os、上の表と同じ 3 つ): `.rodata` dns 5174 → 2518 (見積もり 2237)、websocket 1556 → 1234、elf 15620 → 6778。`EBM_NO_ERROR_TEXT` で 40 / 9 / 37。`.text` は dns 8648 → 7931、文を消した時 6562 → 6729 (種類・offset・値を渡す分)。
- LLVM: 今は `ret i32 -1` だけで、文は IR の comment にしか無い。C と同じ struct と表を、global の定数で持つ。既定は表を持たない (LLVM の利用者は大きさを気にする)。flag で持たせる。
- C++: `futils::error::Error` は文を持つ。既定は文を持つ。
- C++ の実装 (gen/cpp-errors-0074):
  - 戻り値の型は今の `::futils::error::Error<>` のまま。category は今と同じ `lib` で、今まで 0 だった sub_category に種類 (1〜5) を入れる。取り出すのは `brgen::rt::error_kind(err)` (enum `brgen::rt::ErrorKind`、名前は `brgen::rt::to_string`)。category が `lib` で sub_category が 1〜5 の時だけ種類を返し、他 (futils 自身の error、`lib` の 0x101 など、.bgn の fn が返す別の error) は `unspecified`。
  - `brgen::rt` は全ての生成 header が `#ifndef BRGEN_RT_ERROR_DEFINED` の中に出すので、1 つの program に何個 include しても 1 度だけ定義される。
  - 既定では、失敗の所は文字列 literal 1 つと sub_category の即値だけで、確保も例外も無い。成功の道は今と同じ。
  - include の前に `BRGEN_ERROR_DETAIL` を定義すると、失敗の所で `brgen::rt::ErrorDetail` (種類、道、offset、足りない byte 数) を 1 回確保し、`err.as<brgen::rt::ErrorDetail>()` で取れる。文の最後に ` (at offset N)` が付く。確保に失敗した時は、詳細の無い literal の error を返す (成功にはならない)。生成関数は inline なので、`BRGEN_ERROR_DETAIL` は program 全体で同じにすること (ODR)。混ぜても link は通り、気付けない。生成関数の記号は `BRGEN_ERROR_DETAIL` で変わらず (変えるには全ての生成関数の namespace を変える)、標準の C++ で link の食い違いを誤りにする手段は無い (`#pragma detect_mismatch` は MSVC と clang-cl だけ)。bgp-speaker のように、生成 header を include する翻訳単位を 1 つにするのが確かな形。
  - offset は、decode が `RuntimeState::offset` を数える format (入力全体を持つ形) の読み取りの所だけ。検査の失敗、encode、`RuntimeState` の無い format は -1 (分からない)。`input = data` の中の offset は、中では data の先頭から数え (ebmgen が位置を 0 にする)、範囲を出る所 (`brgen::rt::rebase`) で、data を読み始めた位置 (ebmcodegen::util の `range_source_places`) を足して入力の先頭からにする。data をこの関数が入力から読んでいない時は -1。
  - 既定の build の `err.error()` の文は、futils が付ける ` category=lib sub_category=N` で終わる (今までも ` category=lib` が付いていた)。
  - 範囲の中の不足: 範囲の中を lambda で受け、境目で `brgen::rt::invalid_if_short` (終わりの決まった範囲) か `keep_short` (入力全体で終わる範囲) を呼ぶ。入力全体で終わる範囲の「足りない」は sub_category が `0x80000001` になる (外の範囲が「誤り」に変えないための印)。decode の出口で印を消すと全ての return に分岐が増えるので消さない。種類は必ず `error_kind` で見る。
  - 試験: `test/cpp_errors/run.py` (CI の checks の generate)。dns、websocket、bgp の header を 1 つの program に入れ、既定と `BRGEN_ERROR_DETAIL` の 2 回 build して、種類、文、道、offset、足りない byte 数、範囲の境目、偽の種類が出ない事を見る。
  - 文の前と後 (example/dns.bgn):

    | 起きた事 | 前 (int-0102g) | 後 |
    | --- | --- | --- |
    | label の途中で入力が終わる | `decode: DNSLabel::tmp470::label: read bytes failed` | `DNSLabel.label: input ends` |
    | union が条件と別の case を持つ (encode) | `unexpected variant type` | `DNSLabel: the union holds another case than its condition chooses` |
    | 書く先が足りない | `encode: DNSLabel::tmp470::len: write failed` | `DNSLabel.len: output full` |

  - 測った (clang++ -O2、lab-s2、before/after を交互に 5 回ずつ。成功の道の decode + encode):
    - dns の 10 入力: 1 周の中央値 7456 ns → 6240 ns。揺れ (5500〜8800 ns) の中。
    - runner_protocol_message.bgn の 413 入力: 18.20 ms → 18.04 ms。
    - 遅くはなっていない。
    - 大きさ: `.text` / `.rodata`
      - dns: 31604 / 5303 → 31636 / 4807。
      - message: `.text` 818488 → 821896、`.rodata` は 32.5 KB 減 (入力の data を含む)。
      - `BRGEN_ERROR_DETAIL` では `.text` が dns 43088、message 1221000 (+49%)。

## 範囲の中の不足は「足りない」ではなく「誤り」(2026-12-29 承認)

「足りない」は、入力が増えれば直るかもしれない失敗だけに付ける。終わりの決まった範囲の中で byte が
足りない時は、入力が増えても直らないので「誤り」にする。「足りない」を見て続きを待つ利用者が、
来ない byte を待ち続けるのを防ぐ。

例: `n :u8`、`p :Pair(input = input.subrange(n))` (Pair は 4 byte)

- `04 000100`: 範囲の 4 byte が揃っていない。「足りない」。
- `03 000100`: 範囲の 3 byte は揃っていて、Pair が入らない。「誤り」。

| 形 | 範囲の終わり | 不足したら |
|---|---|---|
| `subrange(n)` の n byte がまだ無い | - | 足りない |
| `subrange(n)` の中 (入れ子、終端記号、要素の途中も) | n で決まる | 誤り |
| `subrange(n, off)` の n byte が入力の外 | - | 足りない |
| `subrange(n, off)` の中 | n で決まる | 誤り |
| `input = data`、data は長さつき | data で決まる | 誤り |
| `input = data`、data が `[..]` | data を読んだ入力と同じ | その入力に従う |
| `subrange(.., off)`、範囲なしの `[..]` | 入力全体の終わり | 足りない |

- 決まった範囲の中で読む `subrange(n, off)` も入力全体から読む。そこでの不足は、範囲の中でも「足りない」。
- 読み手 (利用者の reader) が返した失敗は、種類を変えない。接続の切断は、範囲の中でも接続の切断のまま。
- 範囲の byte が揃っておらず、中身も入らない入力は、どちらになってもよい。範囲を先に取る言語は
  「足りない」、順に読む言語 (wuffs) は「誤り」になる。

同じ format の decode は範囲の外からも中からも呼ばれるので、読む所の種類を生成する時には決められない。
範囲に入る所で決める。どの範囲かの判断は `ebmcodegen/stub/util.hpp` の `range_end` 1 つにある。

| 言語 | 形 | 「誤り」 |
|---|---|---|
| python、ruby、zig | 範囲の reader を別の型にし、不足の error を reader の型で決める | `BgnError`、`BgnFailure` (どちらも `kind` が `"INVALID"`)、`error.ValidationFailed` |
| rust、rattle | 範囲の中を closure (async は async block) で受け、境目で種類を変える。async の reader と slice の decode には、error を変えられる reader の型が無い | `DecodeError(場所, InvalidData)`、`ArrayLengthMismatch` |
| go | 範囲の中を関数で囲み、境目で `BgnInvalidIfShort` を呼ぶ (上の「Go の形」) | `BgnKind()` が `invalid` |
| elixir | 範囲の中を fn で囲み (`Runtime.within`)、境目で種類を変える。入力全体の終わりでの不足は内部の種類 `:end_of_input` にし、外の範囲は変えず、公開の `decode` が `:short_input` にする。`off` が入力の終わりより先の `subrange(.., off)` も「足りない」 | `kind` が `:invalid` |
| wuffs | 読む前に範囲の残りを見る。範囲の外の byte を待って中断しない | `#validation failed` |
| java、kotlin、scala、csharp | 範囲の中を `try` で受け、境目で種類を変える。通常の道では何もしない | `BgnError.Kind.INVALID` (kotlin は `BgnException.Kind.INVALID`、scala と csharp は `BgnErrorKind.INVALID`) |
| cpp | 範囲の中を lambda で受け、境目で `brgen::rt::invalid_if_short` / `keep_short` を呼ぶ。成功の道では空の error を比べるだけ | `brgen::rt::error_kind(err)` が `ErrorKind::invalid` |

試験は `test/range_short` (どちらの種類になるか) と `failing_reader.py` (読み手の失敗)。

## Rust と Zig の種類 (2027-01-02 承認: Rust は R-b、Zig は下の 3 行)

4 の「型・enum で分けられる」の Rust と Zig の形。公開 API が変わるので operator の判断を待つ。

### Rust: 今

```rust
#[derive(Debug)]
pub enum Error {
    PropertySetterError(&'static str),
    EncodeError(&'static str, std::io::Error),
    DecodeError(&'static str, std::io::Error),
    TryFromIntError(std::num::TryFromIntError),
    ArrayLengthMismatch(&'static str, usize, usize),
    AssertError(&'static str),
    InvalidUnionVariant(&'static str),   // 生成 code は使わない
    BackwardError(usize, usize),         // 生成 code は使わない
}
```

種類は variant から決まらない。`AssertError` は decode の検査 (invalid)、同じ文の encode の検査 (value)、
`Input is too short for the fields after the array` (short input)、`cannot be written yet` (unsupported)、
`unexpected value` (union)、`Unexpected data` (`decode_exact` の余り) の全部に使われ、
`ArrayLengthMismatch` も decode (範囲の中が余る) と encode (要素の数) の両方にある。生成器は各所で種類を知っているので、値に持たせる。

### Rust: 案 (勧める: R-b)

```rust
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum BgnErrorKind { Unspecified, ShortInput, Invalid, Value, ShortOutput, Unsupported }

#[derive(Debug)]
pub struct BgnFailure {
    pub path: &'static str,                    // "DNSLabel.label"、分からなければ ""
    pub what: std::borrow::Cow<'static, str>,  // "input ends: 5 bytes needed"、"check failed: n <= 10"
    pub offset: Option<u64>,                   // 読み始め。slice の decode と範囲の中では分かる。std::io::Read では None
    pub needed: u64,                           // short input / short output の要る byte 数。分からなければ 0
    pub source: Option<std::io::Error>,        // reader / writer の error
}

#[derive(Debug)]
#[non_exhaustive]
pub enum Error {
    ShortInput(Box<BgnFailure>),
    Invalid(Box<BgnFailure>),
    Value(Box<BgnFailure>),
    ShortOutput(Box<BgnFailure>),
    Unsupported(Box<BgnFailure>),
    Io(std::io::Error),                        // reader / writer のその他の error
    PropertySetterError(&'static str),         // setter だけが返す。今のまま
    TryFromIntError(std::num::TryFromIntError),// From があるので残す
}
impl Error {
    pub fn kind(&self) -> BgnErrorKind;        // Io, TryFromIntError は Unspecified、PropertySetterError は Value
    pub fn failure(&self) -> Option<&BgnFailure>;
}
```

`Display` は他の言語と同じ `"<path>: <what> (at offset N)"`。
今の読み込みの失敗の文には生成器の名前が出る (pcapstat で見つかった: `IPv4Header` の空の入力で
`tmp466 unexpected EOF: need 1 bytes from tmp17`)。案では path が .bgn の名前 (`IPv4Header.version`) になり、tmp の名前は出ない。

| 失敗 | 今 | 案 |
|---|---|---|
| decode: 入力が終わる | `DecodeError("E::data", io UnexpectedEof "unexpected EOF: need 5 bytes from ...")` | `ShortInput { path: "E.data", what: "input ends: 5 bytes needed, 1 left", offset, needed: 4 }` (std::io::Read は残りを言わないので needed 0、offset None) |
| decode: 長さの決まった範囲の中で終わる | `DecodeError(field, io InvalidData "the range ends early: ...")` | `Invalid { path: 中の field, offset }` |
| decode: 配列の後ろの field が入らない | `AssertError("Tail.body: Input is too short ...")` | `ShortInput { needed: 最小 }` |
| decode: 検査、union、範囲の中の余り、`decode_exact` の余り | `AssertError(..)`、`ArrayLengthMismatch(io, n, got)` | `Invalid` |
| encode: 検査、union、要素の数 | `AssertError(..)`、`ArrayLengthMismatch("E::data", want, got)` | `Value { what: "2 elements, but the length is 3" }` |
| encode: 書く先が足りない | `EncodeError("E::x", io WriteZero)` | `ShortOutput { source: Some(io), needed: 分かれば }` |
| まだ書けない形 | `AssertError("... cannot be written yet")` | `Unsupported` |
| setter | `PropertySetterError("setter failed")` | 今のまま (`bool` の代わりの `Result<(), Error>`) |

利用者の変更:

- `Err(Error::DecodeError(_, e)) if e.kind() == UnexpectedEof` → `Err(e) if e.kind() == BgnErrorKind::ShortInput` (または `Error::ShortInput(_)`)。
- `AssertError(s)` / `ArrayLengthMismatch(..)` を見ていた所 → `Invalid(_)` / `Value(_)`。文を比べていた所は `failure().path` と `what` で。
- 自分の error 型に `impl From<brgen の Error>` を書いた所: そのまま通る (型の名前は同じ)。中で variant を全部 match していれば、
  `#[non_exhaustive]` のため `_` の腕が要る。`?` で `std::io::Error` から変換する所は無い (生成 code は From<io::Error> を出さない)。

古い variant を新しい物と並べて残すか: 残さないのを勧める。生成 code が出さなくなった variant を残すと、利用者の
`Error::AssertError(_)` の match は compile は通るが黙って当たらなくなる。消せば compile error で直す所が分かる。
`PropertySetterError` (setter が今も返す) と `TryFromIntError` (From) だけ残す。
`InvalidUnionVariant` と `BackwardError` は今も使われていないので消す。

大きさ: `size_of::<Error>()` は今 40 byte (`ArrayLengthMismatch` の `&str` + 2 つの `usize`)。`BgnFailure` を中に直に持つと 80、
`Box` にすると 40 のまま。dns の decode (std::io::Cursor、成功だけ、7 回を交互に、中央値) は 今 207 ns / 直 201 ns / Box 204 ns で
差は見えない (成功の道は大きさに関係しない)。失敗の時だけ 1 回の確保が増えるので `Box` を勧める (`Result<T, Error>` を小さく保つ)。

R-a (1 つの `Bgn(Box<BgnFailure>)` に `kind` を持たせる) は、利用者が種類で match する時に guard が要るので、R-b を勧める。

### Zig

- 今: `error.EndOfStream` (short input、std の reader の物。2027-01-02 から ebmgen の検査が見つけた入力の終わりも)、`error.ValidationFailed` (decode の invalid と encode の value、まだ書けない形も)、`error.LengthMismatch` (encode の範囲の長さ)、writer の error (short output)。
- 案: `error.EndOfStream` は short input のまま残す (std の `readNoEof` が返す物で、全ての読みで変えると余計な分岐が要る)。
- `error.ValidationFailed` は invalid / value のまま (どちらかは decode か encode かで分かる)。`error.LengthMismatch` を `error.ValidationFailed` にまとめる。
- 新しい名前は `error.Unsupported` 1 つ (まだ書けない形)。short output は writer の error (`error.NoSpaceLeft`) のまま。
- 勧める: この 3 行の変更だけ。5 つの名前にそろえる (`error.ShortInput` など) と、std の reader の error を全部の読みで変換することになり、得る物が無い。

## これは X を意味しない

- 文を固定の API にする事ではない。文は人が読む物で、版で変わりうる。プログラムが分けるのは種類 (と Go の `BgnPath()` などの method) でする。試験で文を比べない (今も比べていない)。
- 配列の要素の番号を全部の言語で出す事は、最初の段では決めない。
- 決まった名前の helper が 2 つの file で重なる穴 (`brgenF16ToFloat32` など) を、ここで直す事ではない。同じ工夫で直せる事を書いただけ。

## 試験への影響

- unictest: 文を比べていない。`UNICTEST_ERROR: <phase>: <reason>` の reason は出力から 1 行拾うだけ (`script/unictest_report.py`)。文が変わると reason が読みやすくなるだけで、合否は変わらない。合否は exit code (decode の失敗は 10) と `inputs.json` の `failure_case` で決まる。
- cross_language: 「decode できたか / 拒んだか」と「落ちたか (`c`)」だけを比べ、文は表示するだけ (`run.py` の compare、README)。ただし「落ちたか」は例外の class で決めている (`driver.py` の `type(e) is Exception`、`driver.rb` の `instance_of?(RuntimeError)`、Java / C# の `BgnError`)。Python と Ruby は class を足したので、driver も `BgnError` を検査の失敗と見る (名前で見る。今までの class そのものも)。
- 種類を足したら、cross_language の driver の JSON に `k` (種類) を足し、言語の間で種類が同じかを比べられる。これは実装の後の段。
- cross_language の nast の driver (`drivers/driver_nast.ts`) は、文が `^\w+(::\w+)*: ` で始まるかで検査の失敗を見分けている。nast は別の生成器だが、同じ文の形にするなら、この正規表現を `.` の道に合わせて変える。

## 代替案

- **言語ごとに文を良くする**: 今のやり方の延長。言語の数だけ同じ判断を書き、文がずれる。却下。
- **generator が EBM の式を .bgn の形で書き直して条件の文にする**: EBM の式は cast などが足された後なので、元の文と違う物になる。ebmgen が brgen の AST から書く方が正しい。
- **例外の class を種類ごとに増やす**: Java などでは自然だが、cross_language の「落ちたか」の判断を壊す。field にする。Python と Ruby だけは、前からの 2 つの class (`EOFError` とその他) を継承で残す。
- **C で値も文字列にする**: snprintf と buffer が生成 code に入り、大きさと「どこに書くか」の問題が出る。値は struct で渡す (handler の型は変えず、macro で足す)。
- **Go で決まった名前の型を各 file に出す** (前の案): 1 つの package に生成 file を何個でも置ける今の使い方を壊す。3 の表の (a)〜(c) も並べたが、(d) を勧める。
