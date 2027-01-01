# FINDINGS

生成された Java と `.bgn` の書き方を、利用者の立場で使って困った事。土台は int-1230d (a34901069) に
`fix/generic-field-argument` を足した物。それぞれ「したかった事 / 起きた事 / 避け方 / 直す所」。

先に、うまく行った事:

- `SequenceOf[SetOf[Sequence[AttributeTypeAndValue]]]` のような generic の入れ子がそのまま使えた。X.509 全体と
  9 種類の extension が182 行 (注釈を含む) で、`tag / length / body / value` の 4 行を型ごとに書かずに済む。
- 実物 117 枚 (JDK の cacerts) と、keytool と openssl で作った物が、decode → encode で同じ byte になった。
  `java.security.cert` との比較 (version、serial、名前、日付、鍵、署名、usage、extension など) で食い違い 0。
- 壊した証明書 20,000 個と、途中で切った物の全部で、`BgnError` 以外の例外は出なかった。

## F1. 入れ子の長さを、encode が作り直さない

- **したかった事**: 中身を変えたら、外側の長さは encode に任せたい。DER は長さが値の前にあり、何段も入れ子になる。
- **起きた事**: 長さの field が同じ format の整数なら、`x :T(input = body)` の encode は長さも作り直す (ADR 0070)。
  DER の長さは可変長なので `DerLength` という format になり、`body :[length.len]u8` と書く。すると作り直されず、
  `Sequence_X.value: the bytes it is written to do not fit the length of body (length.len), which the encode does not set`
  になる。黙って誤った長さを書く事は無い。decode した物をそのまま書く時は長さが合っているので通る。
- **避け方**: `body(bytes)` は長さも置くので、内側から順に `x.body(Der.write(value::encode))` を呼ぶ
  (`test/Tests.java` の `byHand`)。段の数だけ要り、内側は段の数だけ encode し直される。
  試験の証明書 (`test/CertMaker.java`) は、型を使わず tag と byte 列から組み立てた。
- **直す所 (案)**: 設定用の関数 `body(bytes)` は既に `this.length.len = ...` と書ける。encode の作り直しも、
  長さが「別の format の書き込める整数 1 つ」(`a.b`) の時に、同じ事をすればよい。ASN.1、protobuf、QUIC の
  可変長の整数は全部この形。

## F2. OPTIONAL を、tag を先に見て決める形で書けない

- **したかった事**: `critical BOOLEAN DEFAULT FALSE` の後に `extnValue OCTET STRING`。次の tag を見て、どちらかを決める。
- **起きた事**: `next :[1]u8(input.peek = true)` は ebmgen が断る (`(input.peek = ...) is not supported`)。
  文書 (`builtin.md`) には書き方が載っている。
- **避け方**: tag を自分の field として先に読み、省ける物があった時だけ、次の物の tag をもう 1 つの field に読む
  (`Extension` の `tag` と `value_tag`、`TbsCertificate` の `tag` と `serial_tag`)。
  そのため「tag の後だけ」の型 (`IntegerContents`) と「tag から」の型 (`Integer`) の両方が要る。
  省ける物が続く所では使えないので、`TbsTrailer` と `BasicConstraintsItem` は「tag で選ぶ物の配列」にした。
  順番と、同じ物が 2 つない事は `.bgn` に書けず、`Cert.java` で見る。
- **直す所 (案)**: 先読みの field を、読む位置を動かさない読み取りとして出す。encode では書かず、条件に使う値が
  後ろの物と合う事を確かめる必要がある。これが ASN.1 を書く上で一番大きい。

## F3. `[..]` の後に、検査だけの `if` を置けない

- **したかった事**: `BitStringBody` で、`data :[..]u8` の後に「unused が 0 でなければ最後の bit は 0」。
- **起きた事**: 後ろに読む物が無いのに
  `where [..] ends is not known (follow: normal, normal); after it there can be nothing, ...` で断られる。
- **避け方**: `unused == 0 || (...)` と 1 つの式で書く。これは通る。
- **直す所**: `[..]` の後に何があるかの判定で、field を持たない `if` を無い物と見る。

## F4. 型引数が違うと、Java では関係の無い class になる

- **したかった事**: `Sequence_X` と `Sequence_Y` のどれにも使える関数 (中身を encode して `body` に置く、など) を 1 つ書く。
- **起きた事**: 共通の interface が無い。`encode(BgnOutput)` も `decode(BgnInput)` も、型をまたいで呼べない。
- **避け方**: `X::encode` を関数として渡す (`Der.read` と `Der.write`)。呼ぶ所ごとに型の名前を 2 回書く。
- **直す所 (案)**: `encode` / `decode` を持つ interface を 1 つ出し、全部の class が実装する。generic に限らず使える。

## F5. 定数の field も、利用者が入れる

- **したかった事**: `new X509.Oid()` に中身だけ入れて書く。
- **起きた事**: `tag :u8(0x06)` は値が決まっているのに `public int tag = 0` で始まり、入れ忘れると encode の時に
  `Oid.tag: Assertion failed` になる。
- **避け方**: 作る所で毎回入れる。
- **直す所 (案)**: 値が定数 1 つに決まる field は、その値で始める。

## F6. 読めなかった時、入力のどこかが分からない

- **したかった事**: 壊れた証明書のどの byte がおかしいかを言う。
- **起きた事**: `30 03 02 01 05` を読ませると `Sequence_TbsCertificate.tag: Assertion failed` だけが出る。位置も、読んだ値も、
  期待した値も、どこを通って来たかも無い。`T(input = body)` の中では、足りない時の `at offset N` も body の先頭から数える。
  `BgnError` は文だけを持つので、program からは種類も分からない。
- **避け方**: 無い。文をそのまま出す。
- **直す所**: ADR 0074 (誤りはどこで、なぜかを言う) を Java にも。

## F7. 名前を付けない `config.import` が、型を見つけられない時の誤り

- **起きた事**: `config.import("a.bgn")` とだけ書いて `:L` を使うと `Convert Error: IdentType has no base type (ident: L)`。
  generic では `monomorphize: generic type base does not resolve to a struct type; skipped` の警告の後に
  `Convert Error: Unsupported type for conversion: generic_type`。どちらも、行か、どう書けばよいかが無い。
- **避け方**: `der ::= config.import("asn1_der.bgn")` と `der.L`、`der.Seq[der.L]`。
- **直す所**: 「L は a.bgn にある。`name ::= config.import(...)` と書いて `name.L` を使う」と言う error。

## F8. 同じ中身を、入れ子の段の数だけ写して持つ

- **起きた事**: `body` は読んだ後も残り、中の型もまた自分の `body` を持つ。815 byte の証明書 1 枚の decode で、約 16 KB を確保した。
- **困ったか**: 証明書の大きさでは困らない。段の多い大きい値では、大きさ × 段の数になる。

## 共通の asn1_der.bgn について

- `example/asn1.bgn` の `TLV` は使わなかった。tag 番号が 31 以上の形も扱える代わりに、中身は byte 列だけで、長さが最短かを見ない。
- `example/net_app/ldap_ber.bgn` と `snmp.bgn` は、同じ長さの format をそれぞれ持ち、外側の SEQUENCE の中身は byte 列のまま
  (FIXME に「asn1.bgn に共通の物ができてから」とある)。`Sequence[T]`、`SequenceOf[T]`、`Inside[T]` があれば、この 2 つの中身も書ける。
- 違いは長さだけ。LDAP と SNMP は BER なので、最短でない長さも正しい (LDAP は不定長を禁じている: RFC 4511 §5.1)。最短でない長さは
  値だけからは元の byte に戻せないので、`BerLength` は長さの byte 数も持つ必要がある。`DerLength` と別の型にして、
  容器を `Sequence[T, L]` と書けば共用できるはず。**試していない。**
- `example/` に移すなら、容器と単純な型 (`asn1_der.bgn`) と `x509.bgn` はそのまま移せる。Java に頼る所は無い。

## .asn1 から .bgn を作る道具の見立て (作っていない)

`x509.bgn` を RFC 5280 の付録から手で写した時の対応:

| ASN.1 | .bgn | 機械的に出来るか |
|---|---|---|
| `SEQUENCE {...}`、`SEQUENCE OF`、`SET OF` | `Sequence[T]`、`SequenceOf[T]`、`SetOf[T]` | 出来る |
| `CHOICE` | tag で `match` | 出来る (tag が重ならない事は ASN.1 が決めている) |
| `[n] EXPLICIT T` | `Inside[T]` | 出来る |
| `[n] IMPLICIT T` | tag の後だけの型 | 出来る。型ごとに 2 つの形が要る |
| `OPTIONAL`、`DEFAULT` | F2 の形 | **先読みが無いと、形を選ぶ判断が要る**。順番の検査が `.bgn` から落ちる |
| `ANY DEFINED BY`、open type | byte 列か `Any` | 出来る。中身を自動で選ぶ表は別に要る |
| `INTEGER { v1(0), ... }` | 整数と定数 | 値が大きくなければ出来る |
| `SIZE`、値の範囲 | 比較の行 | 簡単な物だけ |
| `SET {...}` (順番が自由) | 「tag で選ぶ物の配列」 | 出来るが、揃っているかは見ない |

F2 (先読み) と F1 (長さ) が直れば、X.509、PKCS、LDAP、SNMP の module の大部分は機械的に写せると見る。今のまま作ると、
OPTIONAL の所で毎回人が形を決める事になり、道具にする得は少ない。ASN.1 の文法を読む部分の大きさは調べていない。
