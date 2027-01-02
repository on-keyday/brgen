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
| ebm2ts (typescript) | 251/458 | 594 | — | — | — | m0103j (※5) |
| ebm2ts (javascript) | 251/458 | 149 | — | — | — | m0103j (※5) |
| ebm2zig | 457/458 | 343 | 3.9 GB | — | — | int-0101b (※6) |

※1 落ちた 1 つは、failure_case を直す前の入力 (b5f16ab4f の前に測った)。今の入力ではまだ測っていない。
※2 100 項の `||` の連鎖で Odin の入れ子の上限に当たる。f7c98d8f が直している。
※3 ocamlopt 1 つが rss 約 4.7 GB を使う。この host では 3 回とも watch (MemAvailable < 3 GB) で止まった。1 つの形式の compile に 4.7 GB かかる事自体が結果。
※4 hikec による message.bgn の build が 57 分たっても終わらず、test は 1 つも終わらなかった。
※5 落ちた 207 入力は、typescript と javascript のどちらでも、全部 decode の `BgnError: integer … is out of the range a number represents exactly; generate with --use-bigint` だった。これは number が 2^53 を超える 64 bit の値を正確に持てないという既知の制限で、ほかの原因で落ちた入力は無い。failure_case の入力で落ちた物も無い。message.bgn の 64 bit の field (id、時刻など) を読むとこうなる。bigint の option set は 458/458。
※6 rpm_taskinfo_caps_or が落ちる (int-0101b)。

## CI

- `script/list_unictest_shards.py --agent-harness fast|all|none` は、`test/unictest_agent_harness.json` の shard を、今の shard に足す。
  - 各 shard は runner × option set ごとに 1 job。message.bgn は 1 つの source なので `--part` では分けられず、1 job が 458 入力を全部回す。
  - 結果は `agent-harness-shard-*` という別の artifact にして、`agent-harness-merge` job でまとめる (artifact `agent-harness-results`)。main の結果と、main との回帰の比べには入らない。
- `fast` は毎回の push で回す: go (std-io)、python、rust (std-io)、cpp、ts (typescript-bigint)。どれも手元の 1 core で 2〜8 分。
- `all` は週 1 回の schedule (build.yml、日曜 18:00 UTC) で回す。1 つでも落ちれば `agent-harness-merge` が失敗する。次は除く:
  - hike: 57 分で終わらず。
  - odin: f7c98d8f の直しが入ったら足す。
  - ts の javascript / typescript: 207 入力が、64 bit の値という既知の制限で必ず落ちる (※5)。同じ生成器は typescript-bigint で毎回回る。
  - p4、z3、json、ascii: message.bgn ではまだ測っていない。
- ocaml は `all` の中で 1 つの job になり、CI (16 GB) で初めて測る。
- 大きい 6 入力は repository に置かない。そのため shard の前に `python test/large_inputs/agent_harness.py` で作る。
- 20 分 (1200 秒) を超える job が CI で出たら、その runner の入力を 2 つの config に分ける。手元の数で一番長いのは csharp の 1077 秒 (古い harness)。
- CI ではまだ回していない。
