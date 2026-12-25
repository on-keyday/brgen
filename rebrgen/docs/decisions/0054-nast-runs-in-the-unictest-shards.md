# nast の試験は、既存の unictest の shard に載せる

## 日付

2026-12-25

## 判断

nast2go / nast2ts を、EBM の生成器と同じ unictest の workflow の shard として CI で流す。
`script/list_unictest_shards.py` が `test/unictest.json` と `test/unictest_nast.json` の両方を読み、
runner と option の組ごとに 1 つの shard を返す。結果は同じ `test_results.json` へ merge する。
nast 自身の試験 (ctest) は、nast2go / nast2ts を建てる job (`build-nast-native`) で流し、失敗すれば
CI の失敗にする。

## 動機

- 「通っていた case が通らなくなったら赤」という検査と履歴の記録は、merge した結果の
  (runner, option, 入力) を見る。同じ file に載せれば nast にもそのまま効くので、
  既知の失敗の一覧を nast のために別に持たなくてよい。nast はまだ生成できない format があり、
  unictest を「全部通ること」では検査にできない。
- **write once generate any language code**。入力 (`test/inputs.json`) と harness (`ebm2<lang>` の
  `unictest.py`) は前から共用している。流す場所も同じにすれば、入力を足すと両方で確かめられる。

## 具体例

- shard の要素は `{"runner", "option_set", "config"}`。`config` はその runner を宣言している file で、
  `script/unictest.py --config` に渡す。
- nast の runner の名前は `nast2<lang>` で、EBM 側の `ebm2<lang>` と重ならない。同じ
  (runner, option) が 2 度現れたら `list_unictest_shards.py` が error にする。
- 実行に要る toolchain は `ebm2<lang>` の `dependency_setup.py` / `mise.toml` を使う。harness が
  同じなので、版を 2 か所に書かない。
- ctest のうち生成した code を動かす物は Go と node が要る。手元では無ければ warning を出して
  登録しないが、CI では `-DNAST_REQUIRE_VALUE_TESTS=ON` で configure の失敗にする。

## これは X を意味しない

- `test/unictest.json` に nast の runner を足すことではない。手元の `script/unictest.py` の既定は
  EBM の runner だけのまま。
- nast の unictest が全部通ることを求めてはいない。求めるのは、通っていた case が通り続けること。

## 代替案

- **nast だけの workflow と、既知の失敗の一覧**: 却下。生成できる format が増えるたびに一覧を直す
  ことになり、後退の検査と履歴も 2 組になる。
- **`test/unictest.json` に足す**: 却下。手元で EBM の runner だけを流す時に、nast の build も要る
  ようになる。
