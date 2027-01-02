# FINDINGS

生成された TypeScript を利用者の立場で使って困った事。土台は int-1229c (b519dfd72)。
それぞれ「したかった事 / 起きた事 / 避け方 / 直す所」。

## F1. 項目が file のどの byte かを、生成 code から取れない

> **その後**: `ebm2ts --trace` で直った。`src/trace.ts` は `DecodeTrace` を受けるだけになり、生成 code の書き換えも `slice()` の上書きも無い。
> 以下は、その前に書いた物。

- **したかった事**: 項目を選ぶと、その byte が光る。
- **起きた事**: `X_decode(reader)` は値だけを返す。利用者に見える位置は、呼ぶ前と後の `reader.offset` だけ。
  入れ子の format、配列の要素、scalar の位置は出ない。文書にも、位置を取る方法は無い。
  `--test-info` の `line_map` は ebm2ts では空で、もし有っても .bgn の行との対応であり、入力の位置ではない。
- **避け方** (`src/trace.ts`、`build.mjs` の `add_trace`):
  1. `slice()` を上書きした `ArrayBuffer` を渡す。生成 code の読み取りは全部 `view.buffer.slice(a, b)` なので、
     subrange の中でも、全部の読み取りの絶対の位置が分かる。**生成 code に触れずに出来る。**
  2. 読んだ物がどの項目かは 1 だけでは分からない。decoder の `const obj: X = {...};` を
     `traced("X", {...})` で包む (build の script による機械的な書き換え)。`Proxy` が代入を見て、
     前の代入の後にあった読み取りを、その項目の物とする。
- **弱い所**: どちらも生成 code の書き方に頼っている。`DataView.getUint32` を直に使う形に最適化されると 1 が、
  変数名が変わると 2 が壊れる (数が合わなければ build は止まる)。bit field の bit の位置は取れない。
- **確かめた事**: この機械にある実物 433 個で、項目の値を範囲の byte と比べて食い違い 0。
  内訳は、byte から作り直した整数と一致 397789、bit field の値を共有の byte の中に含む 52040、
  byte 列は範囲の長さだけの一致 93131。
- **直す所 (案)**: ebm2ts に option を 1 つ足す (例 `--trace`)。reader に省ける口を足し、付けた時だけ code を出す。

  ```ts
  interface Trace {
      enter(type: string, obj: object, offset: number): void;
      field(obj: object, name: string, start: number, end: number, bit?: number, bits?: number): void;
      leave(obj: object, offset: number): void;
  }
  ```

  - 位置は subrange の中でも入力の先頭から数える。生成器の中には既に `runtime_state.offset` がある。
  - bit field は `bit` と `bits` で渡す。これは生成器にしか分からない。
  - `enter` で作りかけの obj を渡せば、F5 (途中までの値) も解ける。
  - 生成器の共通の部分で「読み取りの開始と終わり」を項目に結び付ければ、他の言語にも同じ口を出せる。

## F2. example/zip.bgn から code を作れない

- **したかった事**: ZIP を読む。
- **起きた事**: `ebmgen -i example/zip.bgn` が失敗する。
  `zip.bgn:93: field pkt in fn localHeader is not supported: only encode and decode read or write a field`。
  この検査は 73fc80d96 で入り、例の方が残った。zip.bgn は試験の入力に無いので、気付けない。
  `example/` (feature_test などの試験用の dir を除く) では、他に dq2、ipv6addr、llvm_ir、mactelnet、qr_code、wimax、x64、yara、
  net_app/hpack も ebmgen を通らない。どれが通らないかは、文書に書かれていない。
- **避け方**: build で `fn localHeader` だけを除いた写しから作る。
- **直す所**: `example/zip.bgn` (fn を消す)。例の全部が ebmgen を通る事を見る試験。

## F3. elf.bgn の SymbolTable が、little endian の ELF で誤った値を返す

> **その後**: `example/elf.bgn` を直した (4 つの format とも)。

- **したかった事**: symbol の一覧を出す。
- **起きた事**: `/bin/ls` の `.dynsym` の 1 番は `ce020000 12 ...` で `st_name` は 718。`SymbolTable` は 3456237568 を返す。error は出ない。
  `ProgramHeader` と `SectionHeader` にある `input.endian = estate.endian == ...` の行が `SymbolTable` に無く、big endian で読むため。
  `Relocation`、`RelocationAddend`、`DynamicTags` にも同じ行が無い (この 3 つは定義を読んだだけで、動かしてはいない)。
- **避け方**: 使わない。symbol の一覧は諦めた。
- **直す所**: `example/elf.bgn`。
- **関連**: state の要る `SymbolTable_decode(reader)` も、state 無しで呼べる。`estate.cpu` は undefined のままで、
  黙って 64 bit の形で読む。state を渡せるのは `SymbolTable_decode_impl` の方だが、名前からは分からない。

## F4. 正しい ELF を断る

> **その後**: `example/elf.bgn` を直した。

- **起きた事**: `elf.bgn` は `osabi == 0` と `abiversion == 0` を求める。GNU の拡張を使う file は osabi が 3 で、
  `/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2` も読めない。
- **避け方**: 無い。そこまでの項目と、止まった位置を見せる。
- **直す所**: `example/elf.bgn` (値の範囲を縛らない)。

## F5. 失敗から、どこで何が悪いかが分からない。途中までの値も無い

> **その後**: 直った。`--trace` で、読めた所までの値と、止まった項目の path が取れる (`(incomplete)` は無くなった)。
> error は `BgnError` になり、種類、項目の path、入力の中の offset、足りない byte 数を持つ (ADR 0074)。

- **したかった事**: 壊れた file で、読めた所までを見せ、止まった所を指す。
- **起きた事**: 条件の失敗は全部 `Error("Assertion failed")`。format、項目、条件、値のどれも無い。
  足りない時は `unexpected EOF: need 7 bytes` で、項目も、残りが何 byte かも無い。どちらも普通の `Error` で、
  種類は文を見て分けるしかない。例外なので、読めた分の値は捨てられる。
- **避け方**: 位置は投げられた後の `reader.offset` から。途中までの値は F1 の `Proxy` から。
  読みかけの format が親のどの項目だったかは分からず、`(incomplete)` と出している。
- **直す所**: 生成器。例: `class DecodeError extends Error { format; field; offset; }`。
  subrange の error は既に `SectionHeader.data: ...` と名前を出しているので、同じ形に揃える。

## F6. TypeScript の使い方が文書に無い

> **その後**: `web/doc/content/docs/rebrgen/ts_output.md` に、生成、decode、encode、error の例が出来た。
> `resizeLimit`、`X_decode_impl`、output の大きさの決め方は、まだ無い。

- **起きた事**: `web/doc` には TypeScript の使用例が無く、`{view, offset, resizeLimit?}` の説明も無い。
  生成物の comment は 1 行目だけ。型を読んで `{ view: new DataView(...), offset: 0 }` を組んだ。
  分からなかった事: `resizeLimit` は何か、終わった後の `offset` を読んで良いか、`X_decode_impl` は使って良いか、
  `field494` のような名前に触れて良いか (`X_get_...` を使うべきか)、output は自分で大きさを決めるのか。
- **直す所**: 文書に言語ごとの短い使用例 (decode、encode、error、続けて読む)。reader の型に名前を付けて export し、comment を付ける。

## F7. 小さい file で memory を多く使わせられる

- **起きた事**: `[n]u8` は必ず入力の写し。`input.subrange(size, offset)` は同じ場所を何度でも指せるので、
  全部の section が file 全体を指す 8 MB の ELF (section 120 個) で、使う memory が約 1 GB になる。
  section は 65535 個まで書ける。
- **避け方**: していない。画面でも同じ事が起きる。
- **直す所**: ebm2ts。写しでなく `subarray` の view を返す option。または decode の全体で配れる byte 数の上限 (`resizeLimit` と同じ所に)。

## F8. encode が、固定長の配列の長さの違いを見ない

> **その後**: 直した。長さが違えば、配列を書く前に失敗する。buffer の足りない時の文は元のまま。

- **起きた事**: `t :[4]u8` に 2 byte の `Uint8Array` を渡すと、error は出ず、offset は 4 進み、残りの 2 byte は
  buffer に元から有った値のままになる。6 byte を渡すと、後ろの 2 byte が黙って捨てられる。
  0xee で埋めた buffer に 2 byte の `0101` を渡した結果: `0101eeee`。長さが別の項目にある `[n]u8` は `length mismatch` で失敗する。
- **関連**: buffer が足りない時は `RangeError: Invalid typed array length: 4` で、項目名も、必要な大きさも無い。
  buffer は延びないので、先に大きさを知る必要があるが、大きさを数える関数は無い。
  (この app は encode を使わない。上は小さい試しで確かめた。)
- **直す所**: ebm2ts の encode。

## F9. 実行時に型の情報が無い

> **その後**: `--trace` の `begin` が型の名前を渡すので、enum の表 (`gen/schema.ts`) と `field494` を開く処理は要らなくなった。
> 項目の表を前もって得る方法は、まだ無い。

- **起きた事**: enum は `const` で出るので名前の表は作れるが、どの項目がどの enum かは interface にしか無く、実行時には消える。
  条件つきの項目は `field494` の中にあり、その番号は定義を変えると変わり得る。magic も定数として出ない。
- **避け方**: build で interface を正規表現で読み、項目から enum への表 (`gen/schema.ts`) を作る。`/^field\d+$/` の object は開いて見せる。
  形式を見分ける magic は手で書いた (.bgn との二重の管理)。
- **直す所**: 項目名、型、enum、bit 数の表を出す option。

## F10. 値の範囲と、並びの形が定義に無い

- wasm: section の中身が `[size]u8` で、「個数と、その数だけの要素」の format も無い。app の側で数えて読んだ。
  要素の format が単独で decode できるので、書くのは楽だった。version も見ないので、component model の file を module として読み始める。
- png: `Chunk.data` を種類で分けていない。`IHDR` などは手で結び付けた。
- zip: 大きさを後ろに書く file (bit 3) と ZIP64 は、定義だけでは読めない。前者は directory の大きさで補った。
- **直す所**: それぞれの .bgn。

## 良かった所

- 5 つの形式を同時に読み込んでも、module が分かれているので名前は当たらない (`Type` などは重なっている)。
- 依存が無く、Node はそのまま実行でき、型を消すだけで browser の 1 枚の HTML に入る。
- どの format も `X_decode` を単独で呼べるので、任意の位置から読める。directory から辿る ZIP はこれで書けた。
- `X_get_body` のような getter と、`DosDate_year` のような .bgn の関数は、そのまま使えた。
- 途中で切った入力と 1 byte 壊した入力で、固まる事も、範囲の外を読む事も無かった。
