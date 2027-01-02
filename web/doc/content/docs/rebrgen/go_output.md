---
title: "Go の出力を使う"
weight: 17
---

# Go の出力 (ebm2go) を使う

`ebm2go` が書く Go の code の、失敗の扱いと setter をまとめる (ADR 0074)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2go -i frame.ebm --package=frame -o frame.go
```

format は struct になり、`Read(io.Reader)` / `Write(io.Writer)` と、slice の `Decode` / `DecodeExact` / `Encode` / `Append` などを持つ。.bgn の名前は全部公開され、大文字の無い文字で始まる名前は前に `X` が付く
(`format データ:` は `Xデータ`。Go が取れない文字 (🎅) は `u<16 進>`。ADR 0044)。

## エラー

生成した code の失敗は、公開されない型 (`errorOf<最初の format>`) の `error` で返る。型の名前は file ごとに違うので、
method の interface で見る。どの生成 file の error にも同じ code が使える。

```go
var e interface{ BgnKind() string; BgnPath() string }
if errors.As(err, &e) && e.BgnKind() == "short-input" {
    // 続きを待つ
}
```

| method | 意味 |
|---|---|
| `Error()` | `"Frame.Opcode: check failed: Opcode.is_defined == true"` のような文。人が読む物で、版で変わりうる |
| `BgnKind()` | 失敗の種類 (下の表) |
| `BgnPath()` | 失敗した所の .bgn の名前 (`DNSLabel.label`)。分からない時は `""` |
| `BgnCheck()` | 合わなかった .bgn の条件。無ければ `""` |
| `BgnOffset()` | 入力か出力の中の位置。分からない時は `-1` (今はいつも `-1`) |

| `BgnKind()` | 意味 | 包む標準の error |
|---|---|---|
| `"short-input"` | 入力が終わった。続きが届けば decode できるかもしれない | `io.ErrUnexpectedEOF` (`errors.Is` で見られる) |
| `"invalid"` | 入力が誤り。長さの決まった範囲の中で足りない時もこれ | - |
| `"value"` | encode できない値 (.bgn の検査に合わない、要素の数が長さと違う、union が条件と別の case を持つ、直接書ける member の値が bit 数に入らない) | - |
| `"short-output"` | slice の encode (`EncodeSlice`) で書く先が足りない | `io.ErrShortBuffer` |
| `"unsupported"` | 生成した code ができない事 | `errors.ErrUnsupported` |
| `"unspecified"` | 分からない | - |

何も読む前に終わった `io.Reader` の `Read` は、今までどおり包まない `io.EOF` を返す (stream の終わりの判定に `err == io.EOF` が使える)。
`Write` で `io.Writer` が返した error は、そのまま返る。

## setter

bit を詰めた field (1 byte に複数の field) と、条件で有る無しが決まる field (union の中) は、getter / setter (`FIN()` / `SetFIN(v)`) を通す。

- setter は `bool` を返す。入らない値 (bit 数を越える値、長さの field に入らない長さの配列、条件が選ばない case の field) では
  `false` を返し、何も変えない。この `false` には種類 (`BgnKind`) が無い。
- bit を詰めた field には setter しか書けないので、入らない値は setter で断られ、encode まで来ない。
  encode の `"value"` の「bit 数に入らない」は、直接書ける member (`uint32` に持つ `u24` など) の値だけに出る。
- union の setter は、その field を持つ条件を struct の今の値で決める。条件に使う field を先に書く。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v.Value(&state)` は `v.Value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
- `config.go.union = "noheap"` の union (全ての枝を並べた struct) は、state で枝が決まる物だけ `caseOf` を持つ。decode とセッターが書き
  (k 番目の枝は k、0 は無し)、ゲッターが見る。
