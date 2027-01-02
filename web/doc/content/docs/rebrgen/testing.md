---
title: "Testing"
weight: 4
---

{{< hint info >}}
このドキュメントは AI (Claude) によって生成されたものです。内容に誤りがある場合は [GitHub Issue](https://github.com/on-keyday/brgen/issues) で報告してください。
{{< /hint >}}

# Testing

## unictest.py による自動テスト

`script/unictest.py` はテストの自動化フレームワークです。以下のステップを順番に実行します:

1. `.bgn` ファイルを `ebmgen` で EBM に変換
2. 対象言語のコードジェネレーター (`ebm2<lang>`) を EBM に適用してコードを生成
3. 生成されたコードをコンパイル・実行し、テスト入力のエンコード/デコード結果をバイト単位で期待値と比較する

### 基本的な使い方

```bash
# 特定のジェネレーターでテストを実行
python script/unictest.py --target-runner ebm2go

# 詳細出力でデバッグ
python script/unictest.py --target-runner ebm2go --print-stdout

# 特定の入力ファイルのみテスト
python script/unictest.py --target-runner ebm2go --target-input websocket_frame_valid

# 複数のランナーを同時に指定
python script/unictest.py --target-runner ebm2go --target-runner ebm2rust
```

### 未実装フックの確認

テストを実行すると、コードジェネレーターは `--debug-unimplemented` フラグで起動され、未実装のフックを報告します。テスト失敗のログを確認することで次に実装すべきフックがわかります。

### テストデータ

テスト用 `.bgn` ファイルは `src/test/` にあります。`test/inputs.json` で各入力の名前とパスが管理されています (dns_packet, http2_frame, websocket, varint, bgp など)。

### テストケースの追加

パスはどれも `rebrgen/` からの相対です。

1. **`.bgn` を用意する**: `src/test/` に置きます。実在する形式なら `../example/` に置き、根拠にした仕様の節をコメントに書きます。既にある `.bgn` に入力だけを足しても構いません。
2. **入力を置く**: `test/binary_data/<形式の名前>/<入力の名前>.dat` に置きます。
3. **登録する**: `test/inputs.json` に 1 項目を足します。

```json
{
    "name": "bytes_compare_fixed",
    "binary": "$WORK_DIR/test/binary_data/bytes_compare/fixed.dat",
    "format_name": "BytesFixedList",
    "source": "$WORK_DIR/src/test/bytes_compare.bgn",
    "failure_case": false,
    "hex": true
}
```

| 項目 | 意味 |
|---|---|
| `name` | 入力の名前。全体で重ならないようにする |
| `format_name` | decode する `format` の名前 |
| `failure_case` | `true` なら、decode が失敗すれば合格 |
| `hex` | `true` なら `.dat` は 16 進数のテキスト。空白と改行は無視し、`#` から行末まではコメント。`false` なら中身をそのまま使う |

`failure_case` が `false` の入力は、decode して encode し直した結果が元の入力と同じなら合格です。

追加した入力だけを、1 つの言語で実行します。`--target-runner` を省くと全言語が動き、とても重くなります。

```bash
python script/unictest.py --target-runner ebm2go --target-input bytes_compare_fixed
```

#### 誤りを見つけやすい入力

普通の値を並べた入力は、既にある入力と同じ所しか通らないことが多いです。次のような境目を狙ってください。

- 長さや個数が 0、または型の上限 (`u8` なら 255)
- 比較の境目ちょうどと、その 1 つ隣
- 符号の付いた整数の最小値と -1
- 配列や項目が、入力の最後の byte でちょうど終わる形
- 分岐や繰り返しの中の、bit 単位の項目

`failure_case` は、どんな理由の失敗でも合格になります。1 byte だけ違う成功する入力と組にすると、狙った理由で失敗していることが分かります。

生成そのものが断られるべき `.bgn` は、`inputs.json` ではなく `test/refused/` に登録します。

### unictest_runner.json

各言語ジェネレーターのディレクトリ (`src/ebmcg/ebm2<lang>/`) に `unictest_runner.json` が配置されており、そのジェネレーター固有のテスト設定を記述します。

## nast2kaitai の検査

Kaitai Struct は decode だけなので、unictest とは別に検査します。`test/kaitai_decode/run.py` は unictest と同じ入力を、`ksc` が作った Python と Ruby で decode し、全部の値を `ebm2python` と比べます。`ksc` 0.11、ruby、Python と Ruby の Kaitai の runtime が要ります。

```bash
python test/kaitai_decode/run.py             # 全部 (3 並列で約 1 分半)
python test/kaitai_decode/run.py websocket   # 名前に websocket を含む .bgn だけ
```

`nast2kaitai` が断る format とその理由は `test/kaitai_decode/known.json` にあります。入力を足すか `nast2kaitai` を変えて、断る format が変わった時は、結果を見てから `--update-known` で書き直してください。

## nast2wirespec の検査

`test/wirespec_decode/run.py` は unictest と同じ入力を、`wirespec` が作った C で parse して serialize します。値は全部 `ebm2python` と比べ、byte は入力と比べます。`wirespec` 0.4.2 と C の compiler が要ります。

```bash
python test/wirespec_decode/run.py               # 全部 (4 並列で約 35 秒)
python test/wirespec_decode/run.py quic          # 名前に quic を含む .bgn だけ
python test/wirespec_decode/run.py --changed 8   # 1 つの入力から byte を変えた入力を 8 個ずつ作って足す
```

`nast2wirespec` が断る format とその理由は `test/wirespec_decode/known.json` にあります。変わった時の直し方は `nast2kaitai` と同じです。

## ebmtest.py による EBM スキーマ検証

`script/ebmtest.py` は `ebmgen` が出力する EBM JSON が:

- `ebmcodegen --mode spec-json` で得られるスキーマ定義に適合しているか
- テストケースに定義された期待値と一致しているか (Ref 解決を含む深い等値チェック)

を検証します。

## EBM インタラクティブクエリエンジン

`ebmgen` はデバッグのためのクエリエンジンを内蔵しています。

```bash
# インタラクティブモード
./tool/ebmgen -i input.ebm --interactive

# コマンドラインから直接クエリ実行
./tool/ebmgen -i input.ebm -q "Statement { body.kind == \"IF_STATEMENT\" }"
```

詳細は [EBM API Reference]({{< relref "ebm_api" >}}) を参照してください。

## 開発ワークフロー

1. `python script/unictest.py --target-runner ebm2<lang>` でテストを実行
2. 失敗ログで未実装フックを確認
3. `python script/ebmtemplate.py <Hook> <lang>` でフックファイルを生成
4. フック実装を記述
5. 再びテストを実行して確認
