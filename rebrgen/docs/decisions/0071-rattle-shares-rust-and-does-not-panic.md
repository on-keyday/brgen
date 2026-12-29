# ebm2rattle は ebm2rust の hook を使い、memory の byte を読み、panic しない

## 日付

2026-12-29

## 判断

ebm2rattle は Rust として書ける範囲の Rattle (Rust dialect、`.rs`) を出す。hook は ebm2rust の物を include
して使い、違う所 (入出力、error、panic しない計算) だけを自分で持つ。

- **共有**: `src/ebmcg/ebm2rattle/visitor/` の多くは ebm2rust の hook を include する 1 行の file。違いは
  ebm2rust の `config.byte_slice_io` (ebm2rattle だけが true にする) と、
  `Statement_PROGRAM_DECL_before_class.hpp` で入れ替える config に集める。ebm2rust の出力は変えない。
- **入出力**: `decode(&mut self, input: &[u8], offset: &mut usize)` と `encode(&self, output: &mut Vec<u8>)`。
  stream (`std::io::Read` / `Write`) からは読み書きしない。読むのは全部 `brgen_take`、
  field を切り出して書くのは `brgen_part` を通る。
- **panic しない**: Rattle では panic は unwind せず abort する。値は入力から来るので、decode、encode、getter、
  setter の中の演算は panic しない形にする。
  - `+` `-` `*` は型の幅で折り返す (`wrapping_*`)。`<<` `>>` は幅以上なら 0 (`unbounded_*`)。
    他の言語 (Go など) と同じ値にするため。
  - `/` `%` の 0 割りは `Err(Error::DivisionByZero)`、無い要素は `Err(Error::IndexOutOfRange)`、
    無い field は `Err(Error::AssertError(..))`。Option を返す getter の中では None。
- **値だけを返す関数** (`fn size() -> u32` のように失敗を伝える道が無い物) では、無い field、無い要素、0 割りの
  panic が残る。黙って残さず、生成時に場所付きの warning を出す。今残る物は下の一覧。

## 動機

- write once generate any language code: Rust に似た言語なので、Rust の hook をもう 1 組書いて別々に直す事を避けた。
- 証明を付ける次の段で、契約を書く場所を少なくする。list を読む関数は契約が書けるが、`Read` を実装した
  任意の型と `io::Error` が相手だと「何 byte 読んだか」を書けない。検査が Err を返す形なら、
  panic しない事の証明に、入力についての前提が要らない。

### stream から読まない事で失う物

- 入力の全部を、decode の前に memory に置く必要がある。大きい file や、終わりの分からない接続は、
  使う側が区切りを見つけて切り出す。
- 途中まで届いた入力から続きを読む事はできない。`Error::EndOfInput` の後は、増えた入力で初めから読み直す。
- 1 つの接続から続けて読む時は、`decode_slice` が返す残りか、`offset` を使う。

## 具体例

`data :[n - 1]u8` の長さは `u8::wrapping_sub(self.n, 1)` になる。n が 0 なら 255 byte を読もうとし、
入力が足りなければ `Error::EndOfInput` で終わる。

    self.items.get_mut(self.k as usize).ok_or(Error::IndexOutOfRange)?      // 書き込む場所
    self.items[brgen_index(self.k as usize, self.items.len())?]             // 読む場所

## これは X を意味しない

- **Rattle で compile できた、という意味ではない。** Rattle の compiler は配布された binary が無く、作るには
  32 GiB の memory と数時間が要る。今の確認は全部 rustc (`-C panic=abort -C overflow-checks=on`) による。
  そのため runner は CI の一覧 (`test/unictest.json`) に入れない。Rattle のある機械では
  `src/ebmcg/ebm2rattle/check_with_rattle.py` が同じ試験を `rattle build --unproved` で流す。
- 証明された code を出す、という意味ではない。`--unproved` で通る事が先で、契約はその次。
- どの入力でも abort しない、という意味ではない。自分を含む形式 (木など) を深く入れ子にした入力は
  stack を使い切る事があり、これは他の言語と同じ。memory が足りない時も同じ。
- 折り返した値が正しい、という意味ではない。広い型で計算する事は ebmgen の仕事で、ebm2rattle は独自に広げない。

## 代替案

- **桁あふれを検査して Err にする**: おかしな入力を早く断れるが、他の言語が受ける入力を断る事があり、
  値だけを返す関数の戻り値の型まで変わる。
- **値だけを返す関数を Result にする**: ADR 0057 の「失敗する関数」の判定を ebmgen で広げる話で、呼ぶ側にも
  広がる。別の仕事にした。
- **ebm2rust に option を足すだけにする**: 出力の言語としての名前、error の型、試験の compiler が違うので分けた。

## 残る panic の一覧

2026-12-29 の試験の入力 (309 source) に対する warning を集めた物。`i < xs.length` の loop の中の添字のように、
実際には起きない物も含む (generator はそれを見分けない)。

| source | 関数 | 行 | 式 | panic する時 |
| --- | --- | --- | --- | --- |
| example/archive/ar.bgn | `parseDecimal` | 12 | `s[i as usize]` | 無い要素 |
| example/archive/cpio_newc.bgn | `isHex` | 11 | `s[i as usize]` | 無い要素 |
| example/archive/cpio_newc.bgn | `parseHex` | 20 | `s[i as usize]` | 無い要素 |
| example/asn1.bgn | `Identifier.number` | 91 | `self.extended()` | 無い field |
| example/asn1.bgn | `LongFormTag.value` | 75 | `self.bytes[i as usize]` | 無い要素 |
| example/coap.bgn | `OptionOrPayload.get_option_delta` | 67 | `self.extended_option_delta()` | 無い field |
| example/dnssec.bgn | `keytag` | 90, 92 | `key[i as usize]` | 無い要素 |
| example/http.bgn | `isChunkSize` | 99 | `s[i as usize]` | 無い要素 |
| example/http.bgn | `parseHexSize` | 84 | `s[i as usize]` | 無い要素 |
| example/ip.bgn | `checkSum` | 65, 67 | `data[u64::wrapping_add(u64::wrapping_mul(i, 2), 1) as usize]`, `data[u64::wrapping_mul(i, 2) as usize]`, `data[u64::wrapping_sub((data.len() as u64), 1) as usize]` | 無い要素 |
| example/java_class.bgn | `isModifiedUTF8` | 139 | `bytes[i as usize]` | 無い要素 |
| example/media/opus.bgn | `OpusFrameLength.size` | 84 | `self.second()` | 無い field |
| example/media/opus.bgn | `OpusPacketCode3.isValid` | 141 | `rest % (self.frame_count() as u64)`, `rest / (self.frame_count() as u64)` | 0 割り |
| example/media/opus.bgn | `OpusPacketCode3.isValid` | 136 | `self.padding_length()` | 無い field |
| example/media/opus.bgn | `OpusPacketCode3.isValid` | 143 | `self.lengths[i as usize]` | 無い要素 |
| example/media/opus.bgn | `isChannelMapping` | 17 | `mapping[i as usize]` | 無い要素 |
| example/media/ogg.bgn | `sumOfArray` | - | `data[tmp95 as usize]` | 無い要素 |
| example/mqtt.bgn | `MQTTRemainingLength.value` | 53 | `self.bytes[i as usize]` | 無い要素 |
| example/net_app/redis_resp.bgn | `isDecimal` | 11, 20, 22, 25, 27, 32 | `s[0 as usize]`, `s[i as usize]` | 無い要素 |
| example/net_app/redis_resp.bgn | `isLength` | 38, 40 | `s[0 as usize]`, `s[1 as usize]` | 無い要素 |
| example/net_app/redis_resp.bgn | `isLine` | 46 | `s[i as usize]` | 無い要素 |
| example/net_app/redis_resp.bgn | `parseDecimal` | 55, 58, 61 | `s[0 as usize]`, `s[i as usize]` | 無い要素 |
| example/netcdf3.bgn | `NcDimList.hasOneRecordDim` | 75 | `self.dims[i as usize]` | 無い要素 |
| example/netcdf3.bgn | `isZero` | 29 | `data[i as usize]` | 無い要素 |
| example/qcow2.bgn | `Qcow2Header.count` | 109 | `self.extensions[i as usize]` | 無い要素 |
| example/qcow2.bgn | `hasCompressionType` | 90 | `additional[0 as usize]` | 無い要素 |
| example/quic_varint.bgn | `VarInt.u64` | 11 | `self.value()` | 無い field |
| example/safetensor.bgn | `getTensorSize` | - | `tensor.shape[tmp71 as usize]` | 無い要素 |
| example/softether.bgn | `isUtf8` | 22, 24, 26, 27, 31 | `data[i as usize]`, `data[u64::wrapping_add(i, 1) as usize]`, `data[u64::wrapping_add(i, 2) as usize]` | 無い要素 |
| example/tar.bgn | `is_octal` | 10, 14 | `field[i as usize]` | 無い要素 |
| example/tar.bgn | `oct2int` | 22, 23 | `oct[i as usize]` | 無い要素 |
| example/tcp_segment.bgn | `isZero` | 4 | `data[i as usize]` | 無い要素 |
| example/thrift_compact_protocol.bgn | `ListOrSetHeader.element_count` | 114 | `self.size()` | 無い field |
| example/tls_record.bgn | `QUICVarint.u64` | 295 | `self.value()` | 無い field |
| example/tzdb.bgn | `TZBlock.isOrdered` | 80, 83, 85, 88 | `self.times[i as usize]`, `self.times[u64::wrapping_sub(i, 1) as usize]`, `self.leaps[i_2 as usize]`, `self.leaps[u64::wrapping_sub(i_2, 1) as usize]`, `self.types[i_3 as usize]` | 無い要素 |
| example/tzdb.bgn | `TZBlock64.isOrdered` | 113, 116, 118, 121 | `self.times[i as usize]`, `self.times[u64::wrapping_sub(i, 1) as usize]`, `self.leaps[i_2 as usize]`, `self.leaps[u64::wrapping_sub(i_2, 1) as usize]`, `self.types[i_3 as usize]` | 無い要素 |
| example/tzdb.bgn | `allBelow` | 50 | `data[i as usize]` | 無い要素 |
| example/tzdb.bgn | `hasNoNUL` | 129 | `data[i as usize]` | 無い要素 |
| example/tzdb.bgn | `stdIfUT` | 57 | `std[i as usize]`, `ut[i as usize]` | 無い要素 |
| example/utf8.bgn | `isUTF8` | 3, 7, 11, 12, 16, 17, 21, 22, 26, 27, 28, 32, 33, 34, 38, 39, 40 | `data[i as usize]`, `data[u64::wrapping_add(i, 1) as usize]`, `data[u64::wrapping_add(i, 2) as usize]`, `data[u64::wrapping_add(i, 3) as usize]` | 無い要素 |
| example/websocket.bgn | `Frame.unmask` | 45 | `self.MaskingKey()` | 無い field |
| example/websocket.bgn | `Frame.unmask` | 45 | `self.MaskingKey().unwrap().clone()[(i % 4) as usize]` | 無い要素 |
| example/woff2.bgn | `UInt255.value` | 85, 89 | `self.word()`, `self.low()` | 無い field |
| example/woff2.bgn | `Woff2CollectionDirectory.isIndexInRange` | 183 | `self.fonts[i as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2CollectionDirectory.size` | 190 | `self.fonts[i as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2CollectionFontEntry.hasIndex` | 166 | `self.index[i as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2CollectionFontEntry.isIndexInRange` | 160 | `self.index[i as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2CollectionFontEntry.size` | 173 | `self.index[i as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2File.dataEnd` | 266 | `self.collection()` | 無い field |
| example/woff2.bgn | `Woff2File.dataEnd` | 212 | `self.tables[i as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2File.isOrdered` | 247, 250, 251, 252 | `self.tables[i as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2File.isPaired` | 266 | `self.collection()` | 無い field |
| example/woff2.bgn | `Woff2File.isPaired` | 264, 266 | `self.tables[i as usize]`, `self.collection().unwrap().clone().fonts[j as usize]` | 無い要素 |
| example/woff2.bgn | `Woff2TableDirectoryEntry.entryKind` | 144 | `self.tag()` | 無い field |
| example/woff2.bgn | `Woff2TableDirectoryEntry.isGlyf` | 144 | `self.tag()` | 無い field |
| example/woff2.bgn | `Woff2TableDirectoryEntry.isLoca` | 144 | `self.tag()` | 無い field |
| example/woff2.bgn | `Woff2TableDirectoryEntry.isTransformedLocaEmpty` | 149 | `self.transform_length()` | 無い field |
| example/woff2.bgn | `Woff2TableDirectoryEntry.size` | 149 | `self.transform_length()` | 無い field |
| example/woff2.bgn | `isZero` | 195 | `data[i as usize]` | 無い要素 |
| src/ebm/extended_binary_module.bgn | `Varint.u64` | 1027 | `self.value()` | 無い field |
| src/test/byte_array_cast.bgn | `Length.value` | 32 | `self.octets()` | 無い field |
| src/test/byte_array_cast.bgn | `Length.value` | 32 | `self.octets().unwrap().clone().to_vec()[i as usize]` | 無い要素 |
| src/test/byte_array_cast.bgn | `decimal` | 6 | `digits[i as usize]` | 無い要素 |
| src/test/input_map.bgn | `WsFrame.unmask` | 22 | `self.MaskingKey()` | 無い field |
| src/test/input_map.bgn | `WsFrame.unmask` | 22 | `self.MaskingKey().unwrap().clone()[(i % 4) as usize]` | 無い要素 |
| src/test/member_of_conditional_struct.bgn | `MemberOfConditionalStruct.data_size` | 13 | `self.length()` | 無い field |
| src/test/recursive_function.bgn | `Chain.size` | 11 | `self.next()`, `self.next().unwrap().clone().as_ref()` | 無い field |
| src/test/recursive_function.bgn | `Left.depth` | 32 | `self.next()`, `self.next().unwrap().clone().as_ref()` | 無い field |
| src/test/recursive_function.bgn | `Left.size` | 26, 32 | `self.next().unwrap().clone().as_ref()`, `self.next()` | 無い field |
| src/test/recursive_function.bgn | `Right.depth` | 47 | `self.inner()`, `self.inner().unwrap().clone().as_ref()` | 無い field |
| src/test/recursive_function.bgn | `Right.size` | 41, 47 | `self.inner().unwrap().clone().as_ref()`, `self.inner()` | 無い field |
| src/test/recursive_member.bgn | `BitNode.second` | 34, 39 | `self.next().unwrap().clone().as_ref()`, `self.next()` | 無い field |
| src/test/recursive_member.bgn | `BitNode.third` | 38, 39 | `self.next().unwrap().clone().as_ref()`, `self.next()`, `self.next().unwrap().clone().as_ref().unwrap().next()`, `self.next().unwrap().clone().as_ref().unwrap().next().unwrap().clone().as_ref()` | 無い field |
| src/test/recursive_member.bgn | `Node.second` | 9, 14 | `self.next().unwrap().clone().as_ref()`, `self.next()` | 無い field |
| src/test/recursive_member.bgn | `Node.third` | 13, 14 | `self.next().unwrap().clone().as_ref()`, `self.next()`, `self.next().unwrap().clone().as_ref().unwrap().next()`, `self.next().unwrap().clone().as_ref().unwrap().next().unwrap().clone().as_ref()` | 無い field |
| src/test/state_getter.bgn | `StateGetterItem.double_size` | 36 | `self.size()` | 無い field |

計 32 source、143 箇所 (無い要素 95、無い field 46、0 割り 2)
