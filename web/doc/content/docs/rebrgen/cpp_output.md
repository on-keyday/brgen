---
title: "C++ の出力を使う"
weight: 9
---

# C++ の出力 (ebm2cpp) を使う

`ebm2cpp` が書く C++20 の header の、namespace と失敗の扱いをまとめる。

## 生成

```sh
ebmgen -i dns.bgn -o dns.ebm
ebm2cpp -i dns.ebm --namespace=dns -o dns.hpp
```

出力は header 1 つで、[futils](https://github.com/on-keyday/utils) の `src/include` を `-I` に入れて使う。

```cpp
#include "dns.hpp"

dns::DNSMessage message;
::futils::binary::reader r{::futils::view::rvec(input.data(), input.size())};
if (auto err = message.decode(r)) {
    if (brgen::rt::error_kind(err) == brgen::rt::ErrorKind::short_input) {
        // 続きを待つ
    }
}
```

## namespace

型、定数、関数を入れる namespace は、次の順で決まる。

1. `--namespace=NAME` (`a::b` も書ける)。`--no-namespace` なら、.bgn の指定があっても global に置く
2. .bgn の `config.cpp.namespace = "a::b"`。import した .bgn の指定は使わない
3. どちらも無ければ global

識別子でない名前、C++ の予約語、`std` を含む名前は error になる。

**1 つの program で 2 つ以上の生成 file を使うなら、file ごとに namespace を付ける。** 付けないと、両方にある名前 (`Header`、`Data` など) がぶつかる。

- 1 つの `.cpp` で両方を include すると、compile error になる。
- 別々の `.cpp` で include して link すると、**error が出ないまま、片方の定義が両方に使われることがある** (one definition rule の違反)。大きさの違う型が混ざり、memory を壊しうる。

import した format は、import した側の file の namespace にも入る。`dnssec.bgn` は `dns.bgn` を import しているので、
`dns::DNSMessage` と `dnssec::DNSMessage` は別の型で、互いに代入できない。

namespace の外に残るのは、全部の生成 file が共有する物だけで、`#ifndef` で 1 度だけ定義される:
`brgen::rt` (下の「失敗」)、`BRGEN_` で始まる macro、`bgn_copy` と `brgen_` で始まる関数。

## 失敗

`decode` と `encode` は `::futils::error::Error<>` を返す。成功なら false になる。
文 (`err.error<std::string>()`) は `DNSHeader.id: input ends` のように .bgn の名前で始まる。人が読む物で、版で変わりうる。

種類は `brgen::rt::error_kind(err)` で見る。`err.sub_category()` を直接比べない (同じ種類が 2 つの値を持つことがある)。

| `brgen::rt::ErrorKind` | 意味 |
|---|---|
| `short_input` | 入力が終わった。続きが届けば decode できるかもしれない |
| `invalid` | 入力が誤り。長さの決まった範囲の中で足りない時もこれ |
| `value` | encode できない値 |
| `short_output` | encode の書く先が足りない |
| `unsupported` | 生成した code ができない事 |
| `unspecified` | 生成した code が作った error ではない |

### 失敗しうる関数

失敗しうる関数 (`error(...)` や検査を持つ `.bgn` の関数) は `::futils::error::Error<>` を返し、結果は最後の引数 `bgn_result` に入れる。
失敗した時の `bgn_result` は変わらない。呼び出した関数と、`decode` / `encode` は、受けた error をそのまま返す。

```cpp
/* can fail: assert at half.bgn:2 */
inline ::futils::error::Error<> half(std::uint8_t n, std::uint8_t& bgn_result);
```

### BRGEN_ERROR_DETAIL

生成した header を include する前に `BRGEN_ERROR_DETAIL` を定義すると、`err.as<brgen::rt::ErrorDetail>()` で細かい情報が取れる。

| member | 意味 |
|---|---|
| `kind` | 上の種類 |
| `path` | 失敗した所の .bgn の名前 (`DNSLabel.label`)。分からない時は `""` |
| `offset` | 読み書きを始めた位置。分からない時は `-1` (検査の失敗、encode、位置を数えない format) |
| `needed` | `short_input` で、少なくともあと何 byte 要るか。分からない時は `0` |

失敗した時だけ memory を 1 回確保する。確保できなければ、細かい情報の無い error になる (`as` は `nullptr`)。

**定義するなら program 全体で定義する** (`-DBRGEN_ERROR_DETAIL`)。生成した関数は inline なので、定義した `.cpp` と
していない `.cpp` を混ぜると one definition rule の違反になり、これも link では見つからない。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v.value(state)` は `v.value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
