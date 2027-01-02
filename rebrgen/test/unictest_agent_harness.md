# message.bgn (test/unictest_agent_harness.json): 各言語の数と CI の案

example/agent_harness/runner_protocol_message.bgn の 458 入力 (test/inputs_agent_harness.json) を、各 runner で 1 回ずつ回した数。

## 測った所

- 手元の container: memory 8 GB、swap なし。watch は anon が 6.5 GB を超えるか、host の MemAvailable が 3 GB を切ると run を止める。
- 秒は unictest.py 全体の経過時間。rss は一番大きい子 process の最大 rss。anon は container 全体の anon の最大値で、同じ時に走っていた他の物も含む。
- PL は --parallel-limit。CI は `--parallel-limit 0` (CPU の数) で回す。
- 「harness」の列は、どの版の test harness で測ったかを示す。int-0101b の数は古い harness の物で、そのまま残す。

## 表

| runner (option set) | 通過 | 秒 | rss | anon | PL | harness |
|---|---|---|---|---|---|---|
| ebm2cpp | 458/458 | 229 | 3.4 GB | 3.4 GB | 1 | int-0103j |
| ebm2swift | 458/458 | 139 | 2.2 GB | 2.6 GB | 1 | int-0103j |
| ebm2rust (std-io) | 458/458 | 241 | 1.5 GB | — | 1 | int-0103j |
| ebm2rust (zero-copy) | 458/458 | 238 | 1.9 GB | 2.5 GB | 1 | int-0103j |
| ebm2rust (async) | 458/458 | 262 | 2.0 GB | 1.9 GB | 1 | int-0103j |
| ebm2rust (async-zero-copy) | 458/458 | 260 | 2.4 GB | 2.4 GB | 1 | int-0103j |
| ebm2java | 458/458 | 82 (3 つに分けた和) | 0.4 GB | 0.5 GB | 2 | int-0103c |
| ebm2scala | 458/458 | 162 (同上) | 0.7 GB | 0.85 GB | 2 | int-0103c |
| ebm2kotlin | 458/458 | 280 (同上) | 1.1 GB | 1.16 GB | 2 | int-0103c |
| ebm2go (std-io) | 458/458 | 146 (2 つの和) | 1.9 GB | 2.0 GB | 2 | int-0103c |
| ebm2go (slice-io) | 458/458 | 80 (同上) | 1.6 GB | 1.7 GB | 2 | int-0103c |
| ebm2go (append-io) | 458/458 | 70 (同上) | 1.7 GB | 1.8 GB | 2 | int-0103c |
| ebm2go (bit-stream) | 458/458 | 192 (同上) | 2.3 GB | 2.4 GB | 2 | int-0103c |
| ebm2elixir | 458/458 | 238 | 0.9 GB | 0.9 GB | 1 | int-0103c |
| ebm2wuffs (default / chunked) | 458/458 | 60 / 63 | 0.34 GB | 0.33 GB | 1 | int-0103 |
| ebm2d (default / release) | 457/458 | 229 / 273 | 0.9 GB | 1.6 GB | 2 | int-0103d (※1) |
| ebm2julia (default / release) | 457/458 | 718 / 694 | 1.4 GB | 2.0 GB | 2 | int-0103d (※1) |
| ebm2nim (default / danger) | 457/458 | 513 / 610 | 0.35 GB | 0.8 GB | 2 | int-0103d (※1) |
| ebm2odin (default / speed) | 0/458 | 23 / 21 | 0.2 GB | 0.3 GB | 2 | int-0103d (※2) |
| ebm2ocaml | 測れず | — | 1 回の compile に約 4.7 GB | — | 1 | int-0103j (※3) |
| ebm2hike | 57 分で終わらず | — | 0.5 GB (hikec) | — | 2 | int-0103d (※4) |
| ebm2ada | 458/458 | 120 | 1.45 GB | — | — | int-0101b |
| ebm2c | 458/458 | 472 | 3.9 GB | — | — | int-0101b |
| ebm2csharp | 458/458 | 1077 | 2.9 GB | — | — | int-0101b |
| ebm2dart | 458/458 | 96 | 0.5 GB | — | — | int-0101b |
| ebm2llvm | 458/458 | 456 | 1.9 GB | — | — | int-0101b |
| ebm2lua | 458/458 | 34 | — | — | — | int-0101b |
| ebm2php | 458/458 | 118 | — | — | — | int-0101b |
| ebm2python | 458/458 | 474 | 3.0 GB | — | — | int-0101b |
| ebm2rmw | 458/458 | 118 | — | — | — | int-0101b |
| ebm2ruby | 458/458 | 113 | — | — | — | int-0101b |
| ebm2ts (bigint) | 458/458 | 237 | 2.0 GB | — | — | int-0101b |
| ebm2ts (javascript / typescript) | 250/458 | — | — | — | — | int-0101b (※5) |
| ebm2zig | 457/458 | 343 | 3.9 GB | — | — | int-0101b (※6) |

※1 落ちた 1 つは、failure_case を直す前の入力 (b5f16ab4f の前に測った)。今の入力ではまだ測っていない。
※2 100 項の `||` の連鎖で Odin の入れ子の上限に当たる。f7c98d8f が直している。
※3 ocamlopt 1 つが rss 約 4.7 GB を使う。この host では 3 回とも watch (MemAvailable < 3 GB) で止まった。1 つの形式の compile に 4.7 GB かかる事自体が結果。
※4 hikec による message.bgn の build が 57 分たっても終わらず、test は 1 つも終わらなかった。
※5 ebm2ts の javascript / typescript は、古い harness で 208 入力が落ちた。原因は今の harness でまだ調べていない。
※6 rpm_taskinfo_caps_or が落ちる (int-0101b)。

## CI の案

- `test/unictest_agent_harness.json` は、今の CI の shard とは別の job 群にする。`list_unictest_shards.py test/unictest_agent_harness.json` で shard を作る。同じ runner が 2 つの config にあると、今の script はエラーにするため。
- message.bgn は 1 つの source なので、`--part` では分けられない (1 つの part に全部が入る)。runner × option set ごとに 1 job で回す。
- 手元の数では、20 分 (1200 秒) を超える runner は無い。一番長いのは ebm2csharp の 1077 秒 (古い harness)。その次が ebm2julia の約 700 秒。CI では CPU の数で並べるので、これより短くなる見込み。ただし CI ではまだ測っていない。
- 最初は次を除く:
  - ebm2hike (57 分で終わらず)
  - ebm2odin (直るまで)
  - ebm2ts の javascript / typescript (原因を調べるまで)
- ebm2ocaml は 1 つの別の job に置き、CI (16 GB) で初めて測る。
- job 時間の増え方: 表の秒を全部足すと、手元の 1 回分で約 2 時間 40 分。job を並べるので、CI の全体時間は一番長い job で決まる。手元では 20 分未満。
- 20 分を超える job が CI で出たら、その runner は入力を 2 つの config に分ける。例: 入力名の前半と後半。
