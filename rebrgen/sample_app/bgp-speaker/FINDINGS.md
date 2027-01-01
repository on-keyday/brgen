# 生成した code を使って分かった事

ebm2cpp (int-1230d の build) が `example/bgp.bgn` (ac2cf0bc4 の直しの後) から作った `gen/bgp.hpp` (15245 行) で確かめた。
clang 22、libstdc++、futils (`/opt/futils`)。誤った値は見つかっていない。生成器は直していない。
再現は `test/test.cpp` の名前で書く (`build/test <名前>` で 1 つだけ流せる)。

## まだ残る物

困る順。

### 1. 失敗は文だけで、種類も場所も取り出せない (NOTIFICATION が作れない)
- したかった事: decode の失敗から、RFC 4271 6 の NOTIFICATION (code、subcode、data) と、RFC 7606 の扱い (treat-as-withdraw、attribute discard、session reset) を決める。どちらも「どの attribute の、どの field が、足りないのか値が違うのか」で決まる。
- 起きた事: `::futils::error::Error<>` の文しか無い。同じ入力を `PathAttribute::decode` に渡した時 (`/tmp` の probe、`test/test.cpp` の `rfc7606` と同じ byte):

  | 入力 | 文 | 要る答え |
  |---|---|---|
  | ORIGIN の長さ 2 | `PathAttribute.origin: the subrange has more data than was read category=lib` | treat-as-withdraw (RFC 7606 7.1) |
  | AS_PATH の segment が attribute の外まで | `decode: AsPathSegment::tmp5337::data: read byte array failed category=lib` | treat-as-withdraw (7.2) |
  | NEXT_HOP の長さ 3 | `decode: PathAttribute::tmp5275::next_hop: read byte array failed category=lib` | treat-as-withdraw (7.3) |
  | attribute の長さが入力の外 | `decode: sub_byte_range is longer than the input category=lib` | treat-as-withdraw (RFC 7606 4)、ただし MP_REACH_NLRI なら session reset |
  | OPEN の hold time 1 | `Open.hold: check failed: hold != 1 && hold != 2 category=lib` | NOTIFICATION 2/6 (RFC 4271 6.2) |
  | marker が違う | (BGPHeader の文) | NOTIFICATION 1/1 (6.1) |

  - 「足りない」と「値が違う」の区別は文の言い回しにしか無い。
  - 場所は format 名と field 名だが、分岐の中は `tmp5337` のような内部の名前になる (.bgn を変えると変わる)。byte の位置は無い (`RuntimeState::offset` は中で数えているが、失敗の値には入らない)。
  - 検査の式は文になっているが、どの検査かを表す値は無い。
- 避け方 (今も要る):
  - UPDATE は生成した `Update` を使わず、`WithdrawnRoutes`、`AttributeType`、`PathAttribute` (1 つずつ)、`NetWorkReachabilityInfo` (1 つずつ) に分けて decode した。どの attribute が失敗したかは、自分が渡した範囲で分かる。attribute の長さ (1 か 2 octet) は自分で読み、失敗した attribute を飛ばす (`src/wire.cpp` の `UpdateDecoder`、約 250 行)。
  - (ADR 0074 の C++ の後は不要) 取り下げた経路の長さが合わない時と、prefix が壊れている時を分けるのに、失敗した後の `WithdrawnRoutes::len` を読んでいた。今は `brgen::rt::error_kind(e)` で分ける: 長さの範囲が message の外なら「足りない」(3/1)、prefix が範囲に入らない・/33 以上なら「誤り」(3/10)。
  - (ADR 0074 の C++ の後は不要) OPEN の失敗は、hold time の 2 octet を自分で読み直して 2/6 か 2/0 かを決めていた。今は wire.cpp で `BRGEN_ERROR_DETAIL` を定義し、`brgen::rt::ErrorDetail` の道が `Open.hold` で種類が「誤り」なら 2/6。種類だけでは、hold の検査と subrange の余り (どちらも「誤り」) を分けられないので、道が要る。
  - BGPHeader の失敗は、19 octet あれば marker しか無い、と決め打ちで 1/1 (今も)。
  - UPDATE を attribute ごとに分けて decode する形は今も要る: 種類と道で「どの attribute か」は分かるが、RFC 7606 の扱いは失敗した attribute を飛ばして続けるので、生成した `Update` を 1 度に decode すると、残りの attribute が取れない。
- 直すなら: 生成器。respd (Elixir) には `%Error{kind, path, message, offset, needed}` が入った。C++ にも同じ物が要る。具体的には、
  1. kind: 入力が足りない (`needed` 付き) / 検査の式が偽 / subrange が余る・はみ出す / enum の値が無い、の区別。
  2. path: .bgn の名前での field の道 (`PathAttribute.as_path.segments[0].data`)。分岐の `tmpNNNN` でなく。
  3. offset: 失敗した field の始まりの byte 位置 (全体の先頭から)。
  4. 検査の式を表す値 (式の番号か .bgn の行)。これがあれば、hold time の検査を 2/6 に対応させる表を app が持てる。

### 2. encode は長さの field を埋めない。合わない時の文に field 名が無い
- 起きた事: header の length、`WithdrawnRoutes.len`、`PathAttributes.len`、`PathAttribute` の len、`AsPathSegment.len`、OPEN の `optlen`、`BGPOption.len`、`Capability.len`、`MPReachNLRI.next_hop_len` を全部呼ぶ側で入れる。合わないと encode が `encode: sub_byte_range length mismatch category=lib` で断る (誤った byte は出ない)。どの field かは文に無い。
- 避け方 (今も要る): 大きさを自分で数える (`attr_size`、`as_path_size`、`mp_reach` の `n`)。.bgn に書いてある大きさの知識を app に写すことになる。AS_PATH の幅 (2 か 4) を変えた時に、ここを直し忘れると encode で落ちる。
- 直すなら: 生成器 (subrange の長さを、中を encode してから入れる。`_sub_buf` を既に作っているので、その大きさを len に入れれば足りる)。あるいは「大きさを返す関数」を生成する。

### 3. enum と segment type の値は decode で調べない
- 起きた事: ORIGIN 5、AS_PATH の segment type 9 が decode で通る (表 1 の probe)。
- 避け方: app で調べて treat-as-withdraw (`UpdateDecoder::one`)。RFC 7606 は「message 全体を捨てる」でなく「経路を取り下げたと見なす」なので、.bgn に検査を足すと、かえって 1 の問題 (どの検査か分からない) にぶつかる。
- 直すなら: 1 が直れば .bgn に検査を書ける。今は app で良い。

### 4. IPv4 の NLRI も prefix の長さ 128 まで通る
- 起きた事: `NetWorkReachabilityInfo` は IPv4 (UPDATE の NLRI) と IPv6 (MP_REACH_NLRI) で共通で、`prefix_len <= 128`。IPv4 の /33 は app で 3/10。
- 直すなら: .bgn (address family を引数に取る format にする)。今は app で足りるので触っていない。

### 5. session の状態 (4-octet AS) を渡すのに `decode_impl` と `RuntimeState` を使う
- 起きた事: ac2cf0bc4 で `BGPSessionState` を足した。`decode()` / `encode()` は既定 (2-octet) のまま。session の値で読むには `decode_impl(reader, BGPSessionState&, RuntimeState&)` を呼ぶ。`RuntimeState` は中の物に見える名前で、`{}` で作れば良いことは生成した code を読んで知った。accessor (`AsPathSegment::data(state)`、`Aggregator::as4(state)`) も state を取る。
- 直すなら: 生成器か文書 (state を取る `decode(reader, state)` の形があれば足りる)。

### 6. 生成した header が大きく、compile が遅い
- 起きた事: `bgp.bgn` は BGP-LS、flowspec、SRv6 なども持つので 15245 行。これを include する `wire.cpp` 1 つで、ASan+UBSan -O0 で 16 秒 / 1.1 GB、-O1 で 44 秒 (load 8 の machine)。他の file は 6 秒以下。
- 避け方: generated code を include するのを `wire.cpp` 1 つに限り、他の file は `wire.hpp` だけを見る。ci.sh は -O0。
- 直すなら: 生成器 (使う format から届く物だけを出す選択)、または宣言と定義を分けて出す。

## app 側の事 (生成器の問題ではない)

- 100k 経路で 2 speaker 合わせて約 163 MB (`bench/bench.cpp`)。経路ごとに `Attributes` を写して Adj-RIB-In、Loc-RIB、Adj-RIB-Out に持つため。同じ attribute を共有すれば減る。
- 両方から接続すると、RFC 4271 6.8 の衝突の解決が両側で食い違うことがあり、そのときは両方が 1 度閉じて、次の接続が残る (`two_speakers` はそれを許す)。

## 直した物 (.bgn、ac2cf0bc4)

- 4-octet AS: 両方が capability を出した session で、AS_PATH と AGGREGATOR の AS は 4 octet (RFC 6793 4.1)。前は 2 octet 固定で、その UPDATE は全体が `decode: AsPathSegment::data: read byte array failed` で失敗した。state `BGPSessionState.four_octet_as` で選ぶ形にした。
- AS4_PATH (17) と AS4_AGGREGATOR (18) を 4 octet で読む (RFC 6793 3)。前は data のまま。
- ROUTE-REFRESH (type 5、RFC 2918 3) を読む。前は本文を読まずに ok。
- 知らない type の本文を `unknown` に持つ (読み飛ばさない。encode で同じ byte に戻る)。その type には app が 1/3 を返す。
- capability の route refresh (2) と 4-octet AS (65) を読む。前は data。
- 前の 33 入力は、状態・encode の byte・値とも同じ (`AsPathSegment.data` が if の中に移っただけ)。新しい入力 11 (うち失敗 4)。
