# respd

Redis の protocol (RESP2) を話す小さな server。`example/net_app/redis_resp.bgn` を変えずに `ebm2elixir` で生成した code を使う。
外の package は使わない。data は memory だけに持つ。`127.0.0.1` だけで待つ (認証は無い)。

```sh
# rebrgen/tool に ebmgen と ebm2elixir がある事 (他の場所なら EBM_TOOL_DIR)
cd rebrgen/sample_app/respd
RESPD_PORT=6379 mix run --no-halt
./ci.sh                          # 生成、build、試験 (CI と同じ。network は要らない)
mix run bench/array.exs          # 要素の多い配列が 1 KiB ずつ届く時の時間
mix run bench/memory.exs         # packet の一部を持ち続ける時の memory
```

command: PING ECHO GET MGET SET (EX) DEL INCR DECR SUBSCRIBE UNSUBSCRIBE PUBLISH

| file | する事 |
|---|---|
| `mix.exs` | .bgn から `gen/redis_resp.ex` を作る compiler (`:bgn`) |
| `ci.sh` | 生成からやり直して build し、warning、format、試験を調べる。試験は空いている port を使う |
| `lib/respd/listener.ex` | port を開き、接続ごとに GenServer を始める |
| `lib/respd/connection.ex` | 1 つの接続。`active: :once` |
| `lib/respd/stream.ex` | 途中で切れる byte の列から値を作る |
| `lib/respd/value.ex` | 生成した struct と、ただの値の間 |
| `lib/respd/command.ex`、`store.ex` | command と、key の表 (ETS) |

使って分かった事は [FINDINGS.md](FINDINGS.md)。
