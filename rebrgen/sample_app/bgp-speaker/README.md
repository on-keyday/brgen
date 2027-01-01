# bgp-speaker

C++ の BGP-4 speaker。`example/bgp.bgn` から `ebm2cpp` で生成した code (`gen/bgp.hpp`、commit しない) で message を読み書きする。
`127.0.0.1` だけで待ち、つなぐ。OS の経路表には触らない。標準 library と POSIX socket だけを使う (生成した code は futils の header を使う)。

できる事:
- RFC 4271 の session: OPEN、KEEPALIVE、UPDATE、NOTIFICATION、hold timer、接続の衝突 (6.8)
- capability: 4-octet AS (RFC 6793、持たない speaker との間の AS_TRANS と AS4_PATH も)、multiprotocol (RFC 4760、IPv4 / IPv6 unicast)、route refresh (RFC 2918)
- IPv4 / IPv6 の経路の広告と取り下げ、Adj-RIB-In / Loc-RIB / Adj-RIB-Out、一番簡単な best path (LOCAL_PREF、自分の経路、AS_PATH の長さ、ORIGIN、MED、eBGP、BGP identifier)
- 壊れた UPDATE の扱い (RFC 7606): treat-as-withdraw、attribute discard、session reset
- 途中で切れて届く message、ちょうど 4096 byte の message

```sh
# rebrgen/tool に ebmgen と ebm2cpp がある事 (他の場所なら EBM_TOOL_DIR)。futils は FUTILS_DIR か rebrgen/build_config.json
cd rebrgen/sample_app/bgp-speaker
./ci.sh                  # 生成、ASan+UBSan で build、試験、1 万経路、program を 2 つつないで 1 経路 (約 30 秒)
build/test raw_4096      # 試験を 1 つだけ

# speaker を 3 つ (別の端末で)
build/bgp-speaker --as 65001 --id 10.0.0.1 --port 1791 --peer b:1792:65002 --peer c:1793:65003 --announce 192.0.2.0/24
build/bgp-speaker --as 65002 --id 10.0.0.2 --port 1792 --peer a:1791:65001 --peer c:1793:65003
build/bgp-speaker --as 65003 --id 10.0.0.3 --port 1793 --peer a:1791:65001:passive --peer b:1792:65002:passive
# 標準入力に: show | announce 2001:db8::/32 | withdraw 192.0.2.0/24 | refresh a ipv6 | close a | quit
```

`--peer NAME:PORT:AS[:passive]` (passive: 相手からの接続を待つ)、`--hold 秒` (0 か 3 以上)、`--no-ipv6`、`--two-octet-as` (RFC 6793 を話さない古い speaker として振る舞う)、`--verbose`。

## 100k 経路 (`build/bench 100000`、-O2 で build した時)

| 経路 | a の中で | b に全部届くまで | UPDATE | 取り下げ | memory (2 speaker、1 process) |
|---|---|---|---|---|---|
| 100000 (IPv4 /24、同じ attribute) | 0.15 s | 0.33 s | 99 | 0.10 s | +163 MB (VmHWM 169 MB) |

共有の machine (load 8 前後) で 1 回。ci.sh の中では ASan+UBSan -O0 で 1 万経路 (0.9 s、+42 MB)。

| file | する事 |
|---|---|
| `src/wire.hpp`、`wire.cpp` | message と byte の間。生成した code を include するのはここだけ。NOTIFICATION と RFC 7606 の扱いを決める |
| `src/speaker.hpp`、`speaker.cpp` | 接続、状態 (RFC 4271 8)、RIB、best path、広告 |
| `src/main.cpp` | 引数と、標準入力の command |
| `test/test.cpp` | message の試験、RFC 7606 の 23 の場合、speaker 2〜3 つの session、手で書いた byte を送る peer |
| `bench/bench.cpp` | 経路の数を変えた時間と memory |
| `ci.sh` | 生成からやり直して build し、試験 |

使って分かった事は [FINDINGS.md](FINDINGS.md)。
