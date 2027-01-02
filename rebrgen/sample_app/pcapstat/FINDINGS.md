# 生成した code を使って分かった事

ebm2rust `--zero-copy`。本文は int-1229c (b519dfd72) の時の事。「その後」は f1102d73c の生成器で作り直して確かめた。「その後」の無い項目は、生成物を見て変わっていない事だけを確かめた。
誤った値、crash は見つかっていない。
上から、困る順。「再現」は確かめた物だけを書いた。

## 1. 中の長さの誤りと「まだ届いていない」が、同じ error になる
> **その後** (2027-01-02、f1102d73c): 直った。範囲の中の不足は kind が `InvalidData` になり (`HostName::host_name the range ends early: ...`)、外の入力の不足だけが `UnexpectedEof`。
> app は、ClientHello の全部が届く前でも、誤った長さを待たずに諦める (`a_wrong_length_is_not_waited_for`)。64 KiB の上限は残した。

- したかった事: TCP の stream で、足りないなら待ち、誤りなら諦める。
- 起きた事: `DecodeError(_, io)` の kind が `UnexpectedEof` なら「足りない」と読める。しかし `input.subrange(length)` の中で、中の長さが範囲を越えた時も同じ `UnexpectedEof` になる。外の bytes は全部届いているので、待っても来ない。
  再現: `tls::ServerNameList::decode_slice_direct(&[0, 5, 0, 0, 200, b'a', b'b'])` → `HostName::host_name unexpected EOF: need 200 bytes from tmp831`。
- 避け方: 長さの分が全部揃ってから中を decode する。待つ量に上限 (64 KiB) を付けた。
- 直すなら: 生成器 (範囲の中で足りない時は別の error か、残りの量を error に入れる)。

## 2. example/pcapng.bgn は little-endian の file を読めず、error もそう言わない
> **その後** (2027-01-02、f1102d73c): 変わっていない。`PcapNGBlock::block_body unexpected EOF: need 469762036 bytes` のまま。app は `bgn/pcapng.bgn` を使う。

- 起きた事: 今の機械が書く pcapng はほぼ little-endian。`PcapNGBlock` は `need 469762036 bytes` と言う (長さを逆の順で読んだ)。1 の理由で「まだ届いていない」と同じに見える。.bgn の comment には big-endian だけと書いてある。
- 避け方: `bgn/pcapng.bgn` を書いた。Section Header Block の先頭 12 bytes から byte 順を state に入れ、長さは後で読み直す。
- 直すなら: .bgn (この形なら input.peek が無くても書ける)。

## 3. 2 つの枝にある field は、型が `Variant73` のような名前になる
> **その後** (2027-01-02、f1102d73c): 名前は直った。`data()` は `Option<EthernetFrameData>` で、.bgn の format と field の名前から決まる。app は手で数えるのをやめ、`data()` と `set_data()` を使う。
> 残り: 枝の型が同じでも `V0(Cow<[u8]>)` と `V1(Cow<[u8]>)` に分かれ、どちらがどの枝かは名前から分からない。

- したかった事: `EthernetFrame.data` を読む、入れる。
- 起きた事: `data` は `[..]u8` と `[len]u8` の枝にあり、Rust の型はどちらも `Cow<[u8]>` なのに、`data()` は `Option<Variant73>` を返し、`set_data` も `Variant73` を取る。番号は .bgn を変えると変わりうるので、アプリに書けない。`Struct155` なども同じ。
- 避け方: 読む時は、vlan の tag の有無から header の長さ (14 / 18 / 22) を手で数えた。書く時は、header の bytes を手で作って decode し、encode し直した (`mkpcap` の `frame`)。Ethernet は生成した encode を実質使えていない。
- 直すなら: 生成器 (target の型が同じ枝は 1 つの型にする。違う時も、format と field の名前から型の名前を作る)。

## 4. `--zero-copy` でも `decode_slice` は写しを作る
> **その後** (2027-01-02、f1102d73c): 変わっていない (引数と戻り値の寿命が別のまま)。時間は測り直していない。

- 起きた事: 借りるのは `decode_slice_direct`。名前からも comment からも分からない。1500 bytes の IPv4Packet で 66 ns と 29 ns。
- 避け方: 全部 `_direct` を呼んだ。
- 直すなら: 生成器 (`--zero-copy` では `decode_slice` が借りる)、少なくとも生成物の doc comment。

## 5. Rust の利用者の為の文書が無い
> **その後** (2027-01-02、f1102d73c): 変わっていない。他の言語の `*_output.md` は増えたが、Rust の物は無い。
> **その後** (2027-01-02、error の API): `rust_output.md` ができた。まだ error の事だけ。

- 起きた事: web/doc は「ebm2rust で作る」までで、作った物の使い方 (decode_slice / decode_exact / decode_direct の違い、state の渡し方、setter、error、option) は無い。生成物の pub な関数にも comment が無く、引数は `tmp12`、`tmp12_off` と書かれる。cargo への組み込みの例も無い。
- 避け方: 生成物を読んだ。`build.rs` は自分で考えた。
- 直すなら: 文書、生成器 (doc comment、引数の名前)。

## 6. bit field のある struct だけ `..Default::default()` で作れない
> **その後** (2027-01-02、f1102d73c): 変わっていない。error に出る名前だけ、`bits_critical_option_type` のように中身の分かる物になった。

- 起きた事: `IPv4Header { ttl: 64, ..Default::default() }` が `fields tmp302, tmp359 and tmp148 are private`。`UDPHeader` なら書ける。
- 避け方: `default()` を作ってから 1 つずつ入れた。
- 直すなら: 生成器 (builder か、bits の値も受ける `new`)。

## 7. byte の field が、前の field のせいで setter だけになる
> **その後** (2027-01-02、f1102d73c): 変わっていない (`bits_zero_nextHeader: u32`)。

- 起きた事: `IPv6ChecksumPseudoHeader` の `nextHeader :ProtocolNumber` (8 bits) は、前の `zero :u24` と一緒に 1 つの u32 に入り、field が無い (`has no field named nextHeader`)。.bgn からは予想できない。
- 避け方: `set_nextHeader`。
- 直すなら: 生成器 (byte の境界で始まり終わる field は分ける) か文書。

## 8. state を持ち続けると、入力の buffer を借り続ける
- したかった事: 1 つの buffer を使い回し、`PcapState` を file の最初から最後まで持つ。
- 起きた事: `decode_impl_direct(&mut self, &'a [u8], .., &mut PcapState<'a>)` なので、2 回目に buffer を書けない (E0502)。`PcapState` は bool 1 つで、何も借りていない。
- 避け方: record ごとに state を作り直した。decode が state を変える format では、値を取り出して戻す事になる。
- 直すなら: 生成器 (借りる物の無い struct に `'a` を付けない)。`UDPHeader<'a>` などの `_phantom` も要らなくなる。

## 9. 配列を持つ zero-copy の型は、寿命を縮められない
- 起きた事: `DomainName<'static>` を `DomainName<'a>` の所に渡せない (`invariant`)。`Cow<'a, [DNSLabel<'a>]>` のため。owned の値と借りた値を混ぜて組み立てる時に当たる。
- 避け方: 関数に使わない `'a` を付けた (`mkpcap` の `pointer`)。
- 直すなら: 生成器 (要素が format の配列は `Vec`。中身は decode で必ず作るので、`Cow` にしても借りる事は無い)。

## 10. 途中で切れた packet は、packet の format では読めない
> **その後** (2027-01-02、f1102d73c): 変わっていない。`UDPDatagram` の data が足りない時、`decode_direct` の後に header の値は残っている。

- 起きた事: `IPv4Packet`、`UDPDatagram`、`PcapRecord` などは、data が 1 byte 足りないだけで失敗する。snaplen のある capture では普通の事。
- 避け方: header の format だけを decode し、続きは手で切った。DNS と TLS は `decode_direct` を `default()` の値に呼ぶと、失敗しても読めた所までが残るので、それを使った。これは文書に無く、約束かどうか分からない。範囲 (`input.subrange`) の中は 1 byte 足りないと何も残らないので、ClientHello の extension は 1 つずつ読み直した。
- 直すなら: 文書 (失敗した時に object に何が残るか)。できれば生成器に「ある所まで読む」口。

## 11. format ごとに `Error` が別の型
- 起きた事: module の数だけ、同じ中身の `Error` がある (今は 16 個)。`?` で混ぜるには `Box<dyn Error>` か文字列にするしかなく、「足りないか」を聞くには module ごとに同じ `match` が要る。
- 避け方: macro で trait を実装した (`gen.rs`)。
- 直すなら: 生成器 (共通の実行時の module を分ける option)。

## 12. `Assertion failed` だけでは、どの条件か分からない
> **その後** (2027-01-02、f1102d73c): 条件の文は直った: `IPv4Header.ihl: check failed: ihl >= 5`、`TCPOption.length: check failed: length == 4`。
> 残り: 読む時の失敗には内部の名前が出る (空の入力で `tmp466 unexpected EOF: need 1 bytes from tmp17`)。http の `Field` は `decode_impl` のまま。
> **その後** (2027-01-02、error の API): 空の入力は `IPv4Header.version..ihl: input ends` (`Error::ShortInput`)。内部の名前は出ない。

- 起きた事: IHL が 4 の IPv4 も、長さの違う TCP option も `AssertError: Assertion failed`。format の名前も無い。read の失敗には field の名前があるのに、`need 1 bytes from tmp24` の tmp は意味が無い。`fn decode` の中の失敗は field が `decode_impl` になる (http の Field)。
- 避け方: 呼ぶ側で "ipv4: " などを付けた。
- 直すなら: 生成器 (format の名前、条件の文字列か .bgn の行)。

## 13. 要素の byte 数の長さは、誰も入れない
- 起きた事: `list :[..]T(input = input.subrange(length))` の `length` は setter が無く、要素を 1 度 encode して足した (ClientHello で 3 回)。byte の配列には `set_x` があり、長さも入るので、区別が要る。`Vector[T]` の `length / sizeof(T)` も手で入れた。checksum は `ip.bgn` の `checkSum` が関数として使えて便利だった。
- 直すなら: 生成器 / ebmgen (encode した後で長さを入れる setter)、文書。

## 14. TCP の option が 1 つ誤ると、header 全体が読めない
- 避け方: `TCPHeaderFixed` を先に読み、`TCPHeader` は SYN の mss を見る時だけ。
- 直すなら: 文書 (実際の通信を読む時の形)。.bgn としては仕様どおり。

## 15. 小さい物
- warning が module ごとに数十から 230 出る (f1102d73c で測り直すと 40 から 236) (名前の書き方、使わない mut、余分な括弧)。`#[allow(warnings)]` を付けた。生成物の先頭に無い。
- enum の型に `Hash` と `Ord` が無い。enum は未知の値も持てて、`is_known()` もあり、使いやすい。
- 足りない時の error は毎回 `format!` する。packet が切れている file で 1 回 89 ns。

## 良かった事
- 標準 library だけで動き、module に包んで `include!` するだけで 12 個を混ぜられた (今は 16 個)。名前は衝突しない。
- 壊した file 40000 個 (`tests/captures.rs`) で、生成した code の panic は無かった。長さの誤りで memory を取る事も無かった。
- bit field の getter / setter、DNS の label の union、TCP の option の union は、.bgn の名前のまま使えた。
- 手で書いた byte の計算は、IPv6 の fragment の offset、pcapng の外側だけ。
