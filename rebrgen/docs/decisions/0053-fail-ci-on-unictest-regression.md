# main で通っていた unictest が通らなくなったら CI を失敗にする

## 日付

2026-12-25

## 判断

`brgen-build` に `unictest-regression` job を足す。`unictest-history` に記録された run のうち、
HEAD から遡って最も近い commit のものを基準にし、基準で通っていた case が通らなければ失敗にする。
「通らない」には、実行して失敗した場合のほかに、入力の登録は残っているのにコードの生成や build が
失敗して実行されなかった場合を含む。

2026-12-29 追記: accessor の確認 (`docs/unictest_accessor.md`) が基準で `ok`、今 `fail` の case も後退に数える。
この確認は case の合否を変えないので、それだけでは後退しても誰も気づかない。始めから `fail` の case は数えない。
基準の記録に accessor の結果が無い時 (この追記より前の run) は比べない。

## 動機

- unictest の shard は case が失敗しても成功で終わるので、後退があっても CI の結論は success になる。
- 生成が失敗した case は `results` に載らず `setup_failures` にだけ入る。encode の範囲検査
  ([[0051-encode-int-range-is-a-length-check]]) と bit group の中の format の組み合わせで、43 件がこの形で消えた。
  `results` だけを比べた結果は「後退 0」だった。
- 既知の失敗が 3000 件以上あるので、失敗の件数では判断できない。

## 具体例

- `rebrgen/script/check_unictest_regression.py`: 比較。`.github/workflows/build.yml` の `unictest-regression`: 呼び出し。
- 基準を「main の最新」でなく「祖先の最も近い記録」にするのは、branch を作った後に main で直った case を
  後退と数えないため。

## これは X を意味しない

- **flaky への備えが入ったわけではない**。[[0036-unictest-history-store]] は、ゲート化の前に flaky 耐性を
  入れると決めていた。記録済みの 66 run を順に比べると、失敗になったのは 1 run (4 case) だけだったので、
  quarantine list は作らず、誤報は job の再実行で扱う。誤報が続くなら list を足す。
- **deploy は止めない**。この job を needs に持つ job は無い。main に後退が入った時も Playground は更新される。
- **入力や runner を消したこと、名前を変えたことは後退に数えない**。job summary に件数を出すだけにする。

## 代替案

- **shard を失敗にする**: 既知の失敗で常に赤くなる。却下。
- **2 run 続けて失敗した時だけ赤くする**: 統合 branch は 1 回しか流さないので、merge の前に分からない。却下。
