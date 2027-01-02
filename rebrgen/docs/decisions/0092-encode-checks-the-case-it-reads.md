# encode は、読む union が選ばれた枝を持つかを先に調べる

## 日付

2027-01-02

## 判断

`fn encode` や assert、長さの式が union の member (`if` や `match` の中の field) を読む時、ebmgen はその文の前に

1. 条件がその member の有る枝を選ぶか (「not present」、前から有る検査)
2. **選ばれた枝を union が本当に持つか** (INIT_CHECK の `union_init_encode`、この ADR で足した検査)

を置く。2 は枝ごとに `if <枝の条件> { INIT_CHECK }` で、枝が入れ子なら外側の枝から順に調べる。他の object の
member (`inner.len`) でも、その object の union を調べる。

- encode だけ。decode が作った object は条件と枝が合っている。
- `&&`、`||`、`if` 式の中で読む時は、読む時だけ調べる。利用者が `available(x) &&` と書いた時、1 は要らなくなるが
  2 は残る: `available` は条件だけを見て、union の中身は見ない。
- 生成器ごとの code は要らない。INIT_CHECK は、枝を書く所で既にどの言語も持っている。
- 検査は既定で有効で、`--no-union-read-check` か `config.<lang>.no_union_read_check = true` で切れる (形と優先順位は
  `no_encode_range_check` と同じ)。EBM では、検査の全体を LENGTH_CHECK (`UNION_READ`) が包む。切った時は、読む所の
  動きは言語のまま: **C と C++ は null pointer を読みうる**。Go、Rust、Zig は panic、他は言語の error になる。
  枝を書く所の検査 (前から有る) は切れない。

## 動機

union の条件の field (tag) は、decode の後で利用者が変えられる。その object の encode は、枝を書く所では「the union
holds another case than its condition chooses」で断っていた。しかし書く前に読む所には検査が無く、getter が返す
「無い」をそのまま使っていた。z3 で dns.bgn の入力を作っていて見つかった (Python の TypeError)。小さくした形:

```
format Choice:
    kind :u8
    match kind:
        0 => len :u8
        1 => ptr :u16

format Reads:
    inner :Choice
    fn encode():
        available(inner.ptr) || u8(inner.len) == 5
        output.put(inner)
    fn decode():
        inner = input.get(Choice)
```

`01 00 05` を decode して `kind = 0` にし、encode した時の、前の動き:

| 言語 | 前 |
|---|---|
| C、C++ | null pointer を読んで落ちる |
| Go、Rust、Zig | panic |
| Python、Ruby、Java、C#、D、Julia、Nim、Dart、Kotlin、Swift、Odin | その言語の「値が無い」の error で、場所の名前が無い |
| TypeScript、Lua、PHP | 無い値のまま比べて、check failed |

今は全部の言語で encode の error になる。

## これは X を意味しない

- encode が object の全部を先に調べる事ではない。読む所と書く所で調べる。
- `fn` の中 (encode、decode でない関数) の読みは調べない。`fn` の検査 (ADR 0057) は条件だけを見て、union が
  その枝を持っているかは見ない。encode が union を書く前に `fn` を呼び、中身が条件と違う枝の時は、上の表の「前」と
  同じになる (C と C++ は null pointer を読む)。失敗しないと判定された `fn` は error を返す形を持たない。
- `encode_without_checks` (ADR 0087) では、検査だけの文と一緒にこの検査も無くなる。値を使う文では残る。

## 代替案

- **各生成器の getter の呼び出しを直す**: 同じ検査を言語の数だけ書く事になり、落ちる言語が残りやすい。
- **`available(x)` に枝の検査も含める**: `available` は decode の途中でも使い、encode の前に枝を作る所でも使う。
  意味が変わるので却下。

- **HOLDS_ALTERNATIVE (ADR 0089) を `available` の条件に足す**: 「member が無い」と「違う枝を持っている」が同じ error に
  なり、どちらの field を直せば良いか分からない。

## 同じ所を 2 度見るか

見る。読む前 (この検査)、getter の中、枝を書く前の 3 回、同じ tag (C と LLVM は case の byte) を比べる。読む所と書く所は
別の関数の事が多く (外の format の assert と、中の format の encode)、片方で済ませるには「もう調べた」を渡す必要が有る。
tag の比較 1 回なので、渡さずに 2 度見る。値段は下の表。

encode 1 回の時間 (ns)。`--no-union-read-check` の有無を交互に動かした、75 回 (TypeScript は 120 回) のうち最も速い 1 回。他の仕事が動いている
機械 (6 core のうち 3 つほど使用中) なので、数 % の差は測り方の揺れと区別できない。

| format | 言語 | 検査なし | 検査あり |
|---|---|---:|---:|
| dns.bgn DNSMessage (45 byte) | C | 49.1 | 47.4 |
| | Go | 53.2 | 57.2 |
| | Rust | 38.2 | 37.3 |
| | Python | 11422 | 11800 |
| | TypeScript | 5187 | 5089 |
| probe.bgn Reads (3 byte) | C | 3.7 | 3.6 |
| | Go | 4.8 | 5.1 |
| | Rust | 2.4 | 2.4 |
| | Python | 787 | 783 |
| | TypeScript | 587 | 582 |

Go だけは、別の時に測った時も含めて +5〜8 % だった。

## 影響

example/ と src/test の 805 の .bgn のうち、生成物が変わるのは 35。断る .bgn は増えない。
試験: `test/encode_without_checks/run.py` の `other_case` (全言語)、`test/union_other_case/run.py` (ebm2rmw も)。
