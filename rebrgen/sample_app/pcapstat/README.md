# pcapstat

pcap / pcapng を読み、ethernet、Linux SLL、IPv4 / IPv6、TCP / UDP、ICMP、ARP、DNS、TLS の ClientHello (SNI、ALPN)、HTTP の先頭を開く CLI。
GRE、VXLAN、Geneve、MPLS、IP in IP の tunnel は、中の packet まで開く (8 段まで)。
16 個の .bgn (example の 14 個と `bgn/` の 2 個) から ebm2rust (`--zero-copy`) で作った code を使う。標準 library だけで動く。

```bash
# 先に rebrgen を build しておく (rebrgen/tool に ebmgen と ebm2rust。別の場所なら BRGEN_TOOL_DIR)
cargo build --release
target/release/mkpcap sample.pcap --tunnels 1         # 試しの file を作る
target/release/pcapstat sample.pcap                   # 1 packet を 1 行で
target/release/pcapstat -c --proto tls sample.pcap    # 会話ごとの集計
target/release/pcapstat -q -s sample.pcap             # 速さと最大の memory
cargo test
python3 tests/check_sample.py sample.pcap             # mkpcap の出力を、生成した code を使わずに確かめる
```

- 絞り込み: `--host`、`--port`、`--proto` (全てに合う物だけ)。
- file は stream で読む。memory にあるのは今の packet、会話の表、まだ何か分からない TCP の先頭 (片側 64 KiB まで)。
- TCP の並べ直しは先頭だけ: 早く来た segment を 32 個まで持つ。
- snaplen で切れた packet は、ある所まで開いて `(cut)` を付ける。

| file | 役目 |
| --- | --- |
| `build.rs` | .bgn → `OUT_DIR/*.rs` |
| `bgn/` | example に無い、または使えない format (両方の byte 順の pcapng、Linux SLL、DNS over TCP) |
| `src/gen.rs` | 生成した module の取り込みと、共通の error の trait |
| `src/capture.rs` | pcap / pcapng の stream |
| `src/packet.rs`、`src/app.rs` | header、DNS / TLS / HTTP |
| `src/flow.rs` | 会話、TCP の先頭の並べ直し |
| `src/mkpcap/main.rs` | 生成した encode で試しの file を作る |
| `ci.sh` | 生成、build、試験、`check_sample.py`。CI の `apps` が流す。外の network は使わない |

`Error` の variant を見るのは `src/gen.rs` の macro の 1 か所だけ。他は `is_eof()` を呼ぶ。

しない事: PPTP の GRE、MPLS の中の ethernet、IP の fragment の組み立て、checksum の確認、TCP 以外の再送の扱い、HTTP の 2 つ目からの要求。
