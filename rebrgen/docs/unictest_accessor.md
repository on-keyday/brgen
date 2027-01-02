# unictest の accessor の確認

unictest の decode → encode の確認では、生成したゲッターとセッターは呼ばれない。そのため、壊れていて使えないゲッターやセッターがあっても気づけない。
accessor の確認は、同じ入力でゲッターとセッターを呼ぶ。結果は decode → encode の合否とは別の欄に記録する。ただし、手書きの呼び出し (`calls`) が通らなければ、その入力は失敗になる。

## 何をするか

1. `ebm2<lang> --test-info` は `test_info.json` に `"accessors"` を書く。中身は、各 struct の項目の一覧と、言語でそれぞれをどう読み書きするか。
   - 一覧は EBM から作る (`src/ebmcodegen/stub/accessor_collect.hpp`)。全言語で同じ処理を使う。
   - ゲッターとセッターの名前と形 (method か property か、何を返すか) は、生成器が関数を書いた所で記録した物を使う (`Output::accessor_functions`)。そのため、一覧の名前は code の中の名前と同じになる。
   - 名前を記録しない言語では、その項目を「無い」と扱う。
2. harness は decode → encode の確認を今までどおり行う。その後、同じ program を `--accessor` を付けて、別の process でもう 1 度起動する。
   - 別の process にするのは、segfault、sanitizer、panic が起きても、元の合否が変わらないようにするため。
   - compile は 1 回のまま。
3. `--accessor` の program は次の事をする。
   - 入力を `a` に decode し、`a` を encode する。
   - 新しい object `b` を作る。
   - 一覧の順に `a` のゲッターで読み、`b` のセッターに書く。
   - `b` の encode が `a` の encode と同じ bytes かを見る。
   - `a` に書き戻すのではなく新しい `b` に写すので、何もしないセッターも見つかる。

## 写す順と規則

- 順は宣言の順 (wire の順) で、普通の field と、詰めた bit field を先に写す。その後に property (union の member) を写す。
  - tag は field なので、property を書く時には `b` の tag がもう入っている。
  - property どうしも、field が .bgn に書かれた順に写す (property が内側の union の tag である事があるため)。
    ただし、ある property のセッターの条件が別の property を読むなら、読まれる方を先に写す。複数の arm にある property は最初の arm の位置に並ぶので、後の arm の条件に要る値がまだ無い事がある (`example/mptcp.bgn` の `data_level_length`)。
  - 入れ子の union の arm の property は、外の struct の property の後に写す。
  - 長さが別の値の中にある配列 (`data :[inner.n]u8`) は最後に写す。セッターが長さを書く先が、先に要るため。
- union の property:
  - ゲッターが「無い」(Python の `None`、Rust の `None`) を返したら、今の arm ではないとして飛ばし、`absent` に数える。
  - 1 つの struct の property がどれも「無い」だった時は、理由 `union with no property present` で数える。
- 入れ子の struct: 新しい object に再帰で写し、それを set する。struct の配列も要素ごとに同じ事をする。int、bytes、enum の配列は値ごと写す。
- 長さの field:
  - 長さを一緒に更新するセッター (`set_<array>`) がある配列は、そのセッターで書く。
  - その長さの field は写さない (理由 `length field set by the setter of its array`)。セッターが長さを書かなければ、encode の bytes が違って fail になる。
- 写さない物は、理由ごとに数えて結果に出す。
  - `union holder (copied through its properties)`: union の入れ物そのもの
  - `state variable`
  - `takes a state variable`: 状態変数を引数に取るゲッターやセッター
  - `no getter`、`no setter`
  - `no name in the .bgn`: 名前の無い field (ADR 0044 で利用者向けでない物)。定数か、予約の bit
- 写した数が 0 の時は、`ok` ではなく `skipped` (`nothing copied`) にする。
- field の無い arm: encode はその arm について何も書かず、tag だけで決まる。そのため、union が未設定の新しい object でも、tag を入れれば encode できる (ebmgen はこの arm に encode の INIT_CHECK を出さない)。
  - 失う物: 値を入れた後で tag を field の無い arm に変えると、残った別の arm の値は黙って捨てられる (encode に書かれず、tag を先に見るゲッターからも見えない)。
  - if の block (then、elif、else) も、それぞれを 1 つの arm として同じに扱う。
- 中身が内側の if か match だけの arm: field を書くのは内側の block だけ。そのため、この arm の encode の INIT_CHECK は、自分の先頭ではなく、内側で field を書く各 block の先頭 (内側の INIT_CHECK の前) に出る。
  - 内側がどの block も選ばない値では、何も書かず、check も無い。
  - 内側が block を選べば、今までと同じ所で同じ失敗になる。
  - encode は arm を作らない。確かめるだけで、object を変えない。

## 手書きの呼び出し (`calls`)

`test/inputs.json` の入力に `"calls"` を書くと、decode した object の上で、.bgn の関数を順に呼ぶ。

```json
"calls": [
    {"call": "set_ordinal", "args": [291], "returns": true, "expect_hex": "80000123"},
    {"call": "set_rva", "args": [2147483648], "returns": false, "expect": "unchanged"}
]
```

- `returns`: 返り値。Rust の `Ok(x)` は `x` として比べる。失敗する関数 (ADR 0057) が失敗した時は `"error"` (例: `failing_function_method_ok`)。
- `expect_hex`: 呼んだ後の encode の bytes。
- `"expect": "unchanged"`: 呼ぶ前と同じ bytes である事。範囲の外で false を返す時に、何も変わらない事を見る。
- `"expect": "not encodable"`: 呼んだ後の encode が失敗する事。tag だけを変えて、選ばれた member が無い object を作る時に使う。変わらなかった事は、後の呼び出しで tag を戻して `expect_hex` で見る (例: `src/test/union_member_unset.bgn`)。
- `{"set_array": "data", "bytes": "010203", "returns": true, "expect_hex": "..."}`: byte の配列を、長さも一緒に書くセッターで入れる。
  - セッターが長さを違う所 (写しなど) に書けば、後の encode の失敗か bytes の違いで見つかる。写しの確認では見つからない事がある: 長さを持つ値ごと写すので、セッターが何もしなくても長さが合う。
  - 失敗を返すセッター (Rust の `Err`、Python の property の `ValueError`) は `"returns": false`。例: `src/test/union_member_length_forms.bgn`。
- 引数は整数か bool の関数だけを呼べる。関数の一覧と引数の型は test info の `methods` にある。
- 上限ちょうど、1 つ上、隣の bit を壊さない事は、それぞれ別の呼び出しとして書く (例: `src/test/accessor_calls.bgn` と `src/test/accessor_calls_bits.bgn`)。
- `calls` の無い入力は、今までどおり。
- 結果は同じ行の `calls=<通った数>/<数>` に出し、通らなかった物があれば `fail` にする。
- 通らなかった物があれば、**その入力は失敗になる** (harness の終了 code は 50、`UNICTEST_ERROR: accessor-calls: <理由>`)。写しの確認と違い、`calls` は期待値を手で書いた試験だから。
  - nast のバックエンド (`nast2go`。harness は `ebm2go` の物) は accessor の一覧を出さないので、`calls` は呼ばず、`skipped` になる。`ebm2go` で一覧が無い時は失敗のまま。
  - 呼べなかった時も失敗にする: accessor の code が compile できない、process が途中で止まった、accessor の一覧が無い。
  - 選んで飛ばす時は失敗にしない: `UNICTEST_ACCESSOR=0`、std-io でない option set、compiler が Rattle の時。

## 結果の記録

harness は次の 1 行を stdout に出す。

```
UNICTEST_ACCESSOR: ok|fail|unsupported|skipped: <理由> | copied=N absent=M skipped=<理由>:<数>,... | seconds=S
```

- 写しの確認の結果は、合否と終了 code を変えない (`calls` は変える。上)。unictest の結果の JSON では `output_stdout` に残る。
- decode → encode の確認が落ちた入力 (`failure_case` の入力を含む) は、`skipped: the decode -> encode check failed` になる。
- 状態変数を取るゲッターやセッターを飛ばした写しが `fail` の条件に当たった時は、`fail` ではなく `unsupported` にする (状態変数の値を harness は知らない)。
- `fail` になるのは次の時。理由はそれぞれの最初の 1 つを出す。
  - セッターが失敗した。
  - `b` の encode が失敗した。
  - bytes が違った。この時は、写さなかった項目の理由も一緒に出す。
  - Python では、`a` にある arm を `b` で選ぶセッターが無かった時も fail (`the copy has no arm ...`)。値を持たない arm (field が無い、名前の無い定数だけがある、内側の arm も値を持たない) は、選ばなくてよい (上)。名前の無い bit に定数でない値が入っていれば、bytes の違いで見つかる。
- Rust、Go、Ada で accessor の code が compile できない時は、accessor の code を抜いて建て直す。元の確認はそのまま行い、`fail: compile: <最初の error の行>` を出す。
- CI の summary (`script/render_unictest_summary.py`) は、runner ごとの表に accessor の ok / fail / unsupported の列を足し、fail の一覧を別に畳んで出す。
- `unictest-history` の記録には、case ごとに `accessor` (ok / fail / unsupported / skipped) が残る。CI の `unictest-regression` (`script/check_unictest_regression.py`) は、基準で `ok` だった case が `fail` になったら後退に数える (ADR 0053)。初めから `fail` の物は数えない。`ok` から unsupported、skipped、行が無い、に変わった物は一覧に出すだけにする。
- `UNICTEST_ACCESSOR=0` で accessor の確認を切る。Rust では accessor の code も入れない。時間の比較に使う。

## 言語ごとの事

- Python: getter と setter は property。union の property の getter は、arm が違えば `None` を返す。
- Rust: getter は `Option` を返し、setter は `Result` を返す。std-io だけ。
- Go: getter と setter は method (`X()` と `SetX(v) bool`)。std-io だけ。
  - union の property の getter は、arm が違えば `nil` の pointer を返す (test info の `get_returns` が `pointer`)。型が複数で共通の型に揃う property も、値が無い事がありうれば pointer を返す。
  - 1 bit の property の getter は `*bool` を返す (setter と同じく bool)。
  - どの arm にもある property (union の match が全ての値を覆い、どの case にもその field がある。`..` の error だけの case は、他の case が値を覆いきる時は数えない) で型が共通の型に揃うなら、getter は値を返す (`get_returns` が `value`)。union に条件の arm が入っていない時 (decode していない値) は 0 を返すので、getter からは「無い」が分からない。そのため setter が false を返したら、`absent` に数える。`a` にある arm を setter が拒んだ場合は、`b` にその arm が無いので、`b` の encode が失敗するか bytes が違って fail になる。
  - 内側の arm の accessor で、Go が外の struct に小文字の名前 (`http2Frame_header_type_DATAPadding` など) で書く物は、package の外から使えない。外の accessor が同じ field に届くので、`not exported` として写さない。
  - `calls` の名前は .bgn の名前 (`put_mid`) で書く。Go の method 名 (`PutMid`) は test info の `methods` の `bgn_name` から引く。
- C++: getter と setter は同じ名前の method (`x()` と `x(v) -> bool`)。配列の長さも書く setter は `set_x`。
  - union の property の getter は、`const T*` か `std::optional<T>` を返す (`get_returns` が `pointer` か `optional`)。どちらも arm が違えば空で、Go の値を返す getter に当たる物も `std::optional` なので、「無い」が分かる。
  - 1 bit の property も、getter は `const std::uint8_t*`、setter は `std::uint8_t` を取る (型が揃っている。Go では `*bool` と `bool`)。
- C: getter と setter は struct を取る関数 (`Struct_get_x(&a)` と `Struct_set_x(&b, v) -> bool`)。test info の style は `function`。
  - union の property の getter は、pointer か `OPTIONAL_OF(T)` (`has_value` が false なら無い) を返す。
  - 写した物は、vector の中身と recursive な struct を `a` と共有する。struct を持つ vector と recursive な struct は、確認の側で確保して写し、終わりに確認の側で解放する。`a` は生成された free 関数で解放する。
  - 内側の arm の accessor で、C が内側の struct の名前で書く物 (`Http2Frame_header_type_SETTINGS_get_settings(Http2Frame*)` など) も写す。これらは外の arm の条件も見る (ebmgen の derive_property が外の property の match から作る)。C の union には今の arm を示す物が無いので、条件で見るしかない。
- Ada: getter は関数 `Get_X (A)`、setter は手続き `Set_X (B, V, Done)`。test info の style は `function`。
  - 「無い」事がありうる property には `Has_X (A)` もある (`get_returns` が `optional`)。`Get_X` は `Has_X` が True の時だけ呼べる。2 つの名前の番号は同じ (`Get_X_2` と `Has_X_2`)。
  - 変数や引数の型は test info からは書けないので、生成した package の宣言から読む (`script/ada_spec.py`)。
  - 内側の arm の accessor は package の外から呼べないので、名前を記録しない (`no getter`)。外の accessor が同じ field に届く。
  - 代入が中身を複製するので、写した物が `a` と中身を共有する事はない。

## 見ていない事

- `b` にその arm のセッターを呼んで失敗した時に、`b` が元のまま変わらない事。これは setter_bounds (`test/setter_bounds`) の範囲で、ここでは見ない。
- セッターが範囲の外の値を拒む事 (同じく setter_bounds と encode_range)。
- Rust の zero-copy、async、async-zero-copy、Go の slice-io、append-io、bit-stream の option set (std-io だけ。他は `skipped`)。
