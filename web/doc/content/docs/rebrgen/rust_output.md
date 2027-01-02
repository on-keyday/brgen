---
title: "Rust の出力を使う"
weight: 19
---

# Rust の出力 (ebm2rust) を使う

`ebm2rust` が書く Rust の code の、失敗の扱いをまとめる (ADR 0074)。

## 生成

```sh
ebmgen -i frame.bgn -o frame.ebm
ebm2rust -i frame.ebm > frame.rs               # std::io::Read / Write
ebm2rust -i frame.ebm --zero-copy > frame.rs   # その上に、入力の slice から借りる decode_direct
```

生成した file を 1 つの mod にする。mod ごとに `Error` と `BgnErrorKind` を持つ。

```rust
mod frame { include!(concat!(env!("OUT_DIR"), "/frame.rs")); }

let (value, rest) = frame::Frame::decode_slice(bytes)?;
let bytes = value.encode_to_vec()?;
```

## エラー

decode と encode は `Result<_, Error>` を返す。

```rust
pub enum BgnErrorKind { Unspecified, ShortInput, Invalid, Value, ShortOutput, Unsupported }  // non_exhaustive

pub struct BgnFailure {
    pub path: &'static str,                    // .bgn の名前: "DNSLabel.label"。分からなければ ""
    pub what: std::borrow::Cow<'static, str>,  // "input ends: 5 bytes needed, 1 left"、"check failed: n <= 10"
    pub offset: Option<u64>,                   // 入力の始めからの位置。分からなければ None
    pub needed: u64,                           // short input の足りない byte 数。分からなければ 0
    pub source: Option<std::io::Error>,        // reader / writer の error
}

pub enum Error {                               // non_exhaustive
    ShortInput(Box<BgnFailure>),
    Invalid(Box<BgnFailure>),
    Value(Box<BgnFailure>),
    ShortOutput(Box<BgnFailure>),
    Unsupported(Box<BgnFailure>),
    Io(std::io::Error),                        // reader / writer のその他の error
    PropertySetterError(&'static str),         // setter だけが返す
    TryFromIntError(std::num::TryFromIntError),
}
```

`e.kind()` は種類 (`Io` と `TryFromIntError` は `Unspecified`、`PropertySetterError` は `Value`)、
`e.failure()` は `BgnFailure` (`Io` などでは `None`) を返す。`Display` は他の言語と同じ `<path>: <what>` で、位置が分かれば ` (at offset N)` が続く。
文に生成した code の名前 (`tmp12`) は出ない。

| variant | いつ |
|---|---|
| `ShortInput` | decode で入力が終わった。配列の後ろの field が入る分が無い時もこれ。続きが届けば decode できるかもしれない |
| `Invalid` | decode: .bgn の検査、union の条件、長さの決まった範囲 (`input.subrange(n)`) の中で足りない・余る、`decode_exact` の後に byte が余る |
| `Value` | encode: .bgn の検査、要素の数が長さと違う、union が条件と別の case を持つ、範囲に書いた byte 数がその長さと違う |
| `ShortOutput` | encode: writer が `WriteZero` を返した (`encode_to_fixed` の buffer が足りない) |
| `Unsupported` | 生成した code がまだできない形 (`a subrange with an offset cannot be written yet` など) |
| `Io` | reader / writer が返したその他の error (接続が切れた、など)。そのまま入る |

decode の `ShortInput` は「続きがあれば進めるかもしれない」、`Invalid` は「続きを足しても直らない」で、この 2 つで分けられる。

```rust
match frame::Frame::decode_slice(&buf) {
    Ok((value, rest)) => { /* ... */ }
    Err(e) if e.kind() == frame::BgnErrorKind::ShortInput => { /* 続きを待つ */ }
    Err(e) => return Err(format!("{e}")),
}
```

### 2027-01-02 までの形からの変更

| 前 | 今 |
|---|---|
| `Error::DecodeError(_, e)` で `e.kind() == UnexpectedEof` | `Error::ShortInput(_)` (`e.kind() == BgnErrorKind::ShortInput`) |
| `Error::DecodeError(_, e)` のその他 | 範囲の中で終わる時は `Error::Invalid(_)`、reader の error は `Error::Io(e)` |
| `Error::EncodeError(_, e)` | writer の `WriteZero` は `Error::ShortOutput(_)`、その他は `Error::Io(e)` |
| `Error::AssertError(s)` | decode では `Invalid`、encode では `Value`、まだ書けない形は `Unsupported`。文を見ていた所は `failure().path` と `what` で |
| `Error::ArrayLengthMismatch(..)` | `Error::Value(_)` (`what` は `"2 elements, but the length is 3"`) |

`ebm2rattle` の出力は別の `Error` を持ち、変わっていない。

## 利用者が直す事 (ADR 0089 より前の生成物から)

- state の値で枝が決まる union の field のゲッターは、state を取らなくなった。`v.value(&mut state)` は `v.value()`。
  呼ぶ所から state の引数を消す。
- ゲッターは、decode かセッターがその値に入れた枝を見る。decode の時の state を覚えて渡す事は要らない
  (前は、違う state を渡すと、入っている値があっても「無い」が返った)。何も decode もセッターもしていない値では「無い」。
- セッター、encode、decode は今までどおり state を取る。
