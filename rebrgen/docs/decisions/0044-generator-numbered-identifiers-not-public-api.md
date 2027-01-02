# 生成器採番 (nil-name) の宣言は生成コードの public API に含めない

## 日付

- 判断時期: 2026-07-11 (ebm2java 追加時。ebm2go には同種の慣行が先行して存在)
- 文書化: 2026-07-11

## 判断

EBM 上で名前が nil (= .bgn 著者が命名しておらず、識別子が tmp{id} 形式で
採番される) の宣言 — union 格納フィールド、匿名 variant-arm struct、
hoist された anon-inner accessor 等 — は、生成コードの public 面から
隠す。言語のアクセス制御があるなら強制する (Java: private)。
生成コードの public 面は「.bgn 著者が書いた名前 + property accessor +
encode/decode」だけにする。

## 動機

- **easy to write and read**: 生成コードの利用者 (IDE 補完、javadoc 等)
  に tmpNN が並ぶのは、内部表現の露出であり API の可読性を壊す。
  encode/decode 本体の機械的な冗長さは「オブジェクトコード」として
  許容する一方、型シグネチャに現れる名前は spec 著者の語彙に揃える。
- 内部表現 (union の格納方式等) を将来変更する自由度を保つ。

## 具体例

- ebm2java: `is_nil(field_decl.name)` / `is_nil(struct_decl.name)` で
  private/public を切替。hoisted anon-inner accessor
  (`hoisted_accessor_inner_ident` が返るもの) も private。
  Java の private nested member は同一トップレベルクラス内から
  アクセス可能なので、生成参照は全て外側クラス内に閉じていて成立する。
- ebm2go: nil-name の setter/getter は小文字始まり (unexported) で emit
  される (同じ原則の Go 版)。

## これは X を意味しない

- 「tmpNN 識別子を消す」ではない。生成コード内部では引き続き使う。
  隠すのは可視性であって存在ではない。
- 全 backend への即時義務ではない。アクセス制御の無い言語 (python 等) は
  命名規約 (`_` prefix 等) 相当の手段があれば従う、なければ現状維持。
- property accessor は nil-name 由来でも public のままにする場合がある
  (encode/decode のように公開契約の一部であるもの)。基準は「利用者が
  正常系で呼ぶ必要があるか」。

## 例外: C# の名前の無い入れ子の format (2026-12-25)

- C# は field の型を field より狭い公開範囲にできない (CS0053)。
- 名前の無い入れ子の format (`inner :format:`) の型は、.bgn の著者が名前を付けた public な field の型になる。
- そのため ebm2csharp では、この型の class だけを public にする。variant の arm は internal のまま。
- 名前 (tmpN) は番号なので安定しない。生成 code のその class に、そのことを 1 行の comment で書く。番号の安定化は別の議題で扱う。
- 同じ制約を持つ言語は今は無いので、C# 限定とする。

## 枝ごとに型の違う field の型の名前 (Rust、2026-12-26 承認、2026-12-29 実装)

利用者が書く必要のある型には、番号でなく、形式と場所から名前を付ける。

枝ごとに型の違う field (`match kind: 1 => data :A, 2 => data :B`) は、Rust では getter と setter に
enum が出る。その名前は `Variant73` のような番号で、.bgn の離れた所を直すだけで変わった。

- 名前は `<format の名前><field の名前>`。field の名前は `_` を除いて PascalCase にする
  (`EthernetFrame` の `data` → `EthernetFrameData`)。
- 枝の型の並びが同じ field は 1 つの enum を共有する。.bgn で最初の field が enum の名前になり、
  他の field の名前は `pub type` の別名になる。型を分けると、field の間で値を渡せなくなる。
- 名前がもう使われていれば `Value` を付ける (`LCPDataValue`)。それも使われていれば、生成器は field と
  2 つの名前を挙げて止まる。番号を足して避ける事はしない。番号は離れた変更で動くため。
- 枝 `V0`、`V1` は変えない。その field の枝の順だけで決まる。
- 対象は、format 自身の getter と setter に出る enum だけ。union の入れ物 (`tmp264: Variant148`) と、
  枝の中の名前の無い struct の getter (`Struct666_data`) にだけ出る enum は、番号のまま。

ebm2rattle は同じ hook を使うので同じ名前になる。試験は `test/branch_type_names` と、`test/refused` の
`branch_type_name_taken`。

## ASCII でない名前の文字 (Go、Dart、2027-01-02)

.bgn の名前 (`format データ:`、`名前 :u8`、`format 🎅サンタΑa:`) は、言語が取れる文字ならそのまま書く。

- 言語が取れない文字は `u<16 進>` にする (🎅 は `u1f385`)。Elixir の module の名前と同じ形。
  Unicode の表は持ち込まない: 取れる文字は ASCII の英数字と `_`、Latin-1 と Latin Extended-A の文字、
  ギリシャ、キリル、かな、CJK の漢字だけとみなし、他は全部 `u<16 進>` にする
  (`ebmcodegen::util::escape_name_letters`、`is_common_name_letter`)。
- Go: 公開する名前は大文字で始まる。先頭が大文字の無い文字 (`データ`、`名前`、`é`) なら、前に `X` を付ける
  (`Xデータ`、`X名前`。protoc-gen-go と同じ)。先頭が Unicode の大文字 (`É`、`Σ`) ならそのまま。大文字かどうかは
  ASCII、Latin-1、Latin Extended-A、ギリシャ、キリルの範囲だけで見る (`is_small_range_upper`)。
  `🎅サンタΑa` は `U1f385サンタΑa`。
- Dart: 名前は ASCII だけなので、ASCII でない文字は全部 `u<16 進>`。型の名前は先頭を大文字にする
  (`データ` は `U30c7u30fcu30bf`、`名前` は `u540du524d`)。
- 形式と場所から付ける名前 (ADR 0083) も、.bgn の文字を残したうえで同じ規則で書く。
- 変わった後で別の名前と同じになる時 (`名前` と `X名前`、`データ` と `U30c7u30fcu30bf`) は、
  生成器は 2 つの名前を挙げて止まる。番号を足して避ける事はしない。
- error の文の中の名前は .bgn の名前 (UTF-8) のまま。

### 全部の生成器の既定 (2027-01-02)

- 既定は「ASCII でない文字は全部 `u<16 進>`」。mapping (`MappingTable::name_letters`) が、.bgn の名前には
  identifier modifier の前に、場所の名前には style の前に当てる。ASCII だけの名前は変えない
  (ASCII だけの .bgn の出力は、全部の生成器で 1 byte も変わらない)。
- ASCII でない文字をそのまま書ける言語は `keep_name_letters()` で既定を外す: Ada、C、Elixir、Julia、Nim、
  OCaml、PHP、Ruby、Swift (この生成器がそのまま書き、言語が取る)。Go と Dart は上の自分の規則を持つ。
- 既定の下で 2 つの型の名前が同じになる時も、上と同じく error (`check_type_names`)。
- 生成後の名前は test_info.json の `type_names` (.bgn の名前 -> code の名前) でたどれる。試験の
  harness は format をこの名前で書く。
- nast2kaitai の .ksy と nast2wirespec の .wspec の名前も `u<16 進>` (どちらも名前は ASCII だけ)。

試験は `src/test/non_ascii_names.bgn` (inputs の `non_ascii_names_*`)。
