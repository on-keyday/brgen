## 5. テストと検証

### 5.1 `unictest.py`による自動テスト
`script/unictest.py`スクリプトは、`script/unictest_setup.py`と連携して、包括的な自動テストおよび開発ワークフローを提供します。以下のステップを調整します。
1.  **EBM生成**: ソースファイル (例: `.bgn`ファイル) を`ebmgen`を使用してEBM形式に変換します。
2.  **コードジェネレーター実行**: 生成されたEBMファイルを使用して、ターゲットコードジェネレーター (例: `ebm2rust`) を実行します。
3.  **ビジターフックデバッグ**: `unictest.py`が未実装のフックをチェックするモードで実行されると（例：セットアップ中やコードジェネレーターが最初に実行される際）、`--debug-unimplemented`フラグを*コードジェネレーター実行可能ファイル*（例：`ebm2python`、`ebm2rust`）に自動的に渡します。このフラグは、コードジェネレーターに未実装のビジターフックを識別して報告するよう指示します。
4.  **テスト実行**: 「test」モードで、言語固有のテストスクリプトを実行して、生成された出力と期待される結果を比較します。
このフレームワークは、反復的なタスクを自動化し、ビジターフック実装のステータスに関する明確なフィードバックを提供することで、開発プロセスを簡素化します。

### 5.2 `ebmtest.py`
`ebmtest.py`は、`ebmgen`によって出力されたEBM JSON (`.ebm`) がスキーマ定義 (`ebmcodegen --mode spec-json`で取得) に準拠し、Ref解決の深い等価性チェックを含むテストケースで定義された期待値と一致することを検証します。

### 5.3 EBMインタラクティブクエリエンジン
`ebmgen`実行可能ファイルには、EBMファイルを検査するための強力なクエリエンジンが含まれており、インタラクティブデバッガ (`./tool/ebmgen -i <path/to/input.ebm> --interactive`) または直接コマンドライン実行 (`./tool/ebmgen -i <path/to/input.ebm> -q "Query"`) を介して使用できます。
クエリ構文は`<ObjectType> { <conditions> }`であり、`Identifier`、`String`、`Type`、`Statement`、`Expression`、`Any`オブジェクトタイプをサポートし、比較、論理演算、包含チェックに`==`、`!=`、`>`、`>=`、`<`、`<=`、`and`、`or`、`not`、`contains`を使用します。フィールドアクセスは、`Ref`タイプのポインタのような間接参照に`->`を使用し、修飾名の一致に`.`または`[]`を使用します。リテラルには数値 (10進数/16進数) と二重引用符で囲まれた文字列が含まれます。

### 5.4 テストケースの追加

テストケースは「フォーマットを書く」「ワイヤデータを書く」「`test/inputs.json` に登録する」の 3 つで追加します。

1. フォーマットを `src/test/*.bgn` に書く (または `example/` に置く)。ファイルの先頭に、そのレイアウトを決めるコメントを添えると、あとからデータを読む人がバイト列を追いやすくなります。
2. ワイヤデータを `test/binary_data/<フォーマット名や機能名>/<ケース名>.dat` に置く。`hex` が `true` のデータは、2 桁の 16 進数の組を空白 (や改行) で区切ったテキストファイルで、 `#` から行末までがコメントになります。改行は LF/CRLF のどちらでも読めます。`hex` が `false` のファイルはテキストではなく生のバイト列です。
3. `test/inputs.json` の配列に、次のような 1 要素を追加する。

```json
{
    "name": "record_stream_two",
    "binary": "$WORK_DIR/test/binary_data/record_stream/record_stream_two.dat",
    "format_name": "RecordStream",
    "source": "$WORK_DIR/src/test/record_stream.bgn",
    "failure_case": false,
    "hex": true
}
```

* `$WORK_DIR` は `rebrgen` ディレクトリです。
* `format_name` は `.bgn` に書いた `format` の名前で、`source` はその `.bgn` の場所です。
* `failure_case` が `true` のデータは、**デコードがエラーになること** を期待する入力です (同じフォーマットの正常系と対にして用意するのが普通です)。
* 1 つのフォーマットにつき、正常系・`0` 件の境界・失敗系をそれぞれ用意するのがわかりやすい書き方です。そのほかに誤りを見つけやすい入力は `../web/doc/content/docs/rebrgen/testing.md` にあります。

追加したら、そのテストだけを実行して確認できます。

```
cd rebrgen
python script/unictest.py --target-runner ebm2go --target-input record_stream_two --print-stdout
```

`--target-input` と `--target-runner` は複数指定できます。`--target-runner` を省くと全言語が動き、とても重くなるので、必ず言語を指定してください。`unictest.py` は `tool/unictest` と `tool/ebmgen`、そして各言語の `ebm2<lang>` を使うので、事前にビルドを済ませておく必要があります (詳しい手順は `development_setup.md` を参照してください)。
