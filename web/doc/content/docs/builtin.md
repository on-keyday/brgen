---
title: "Builtin"
weight: 1
# bookFlatSection: false
# bookToc: true
# bookHidden: false
# bookCollapseSection: false
# bookComments: false
# bookSearchExclude: false
---

# Builtin 関数

brgen(lang)のビルトイン関数について記述する

```
input.endian = endian
```

デフォルトのエンディアンを指定する構文である。
endian に指定されたエンディアンに変更される。
なお、endian の中身が定数ならば静的に決定され、
そうでないなら実行時に動的に決定するようなコードを生成する。
top level に記述すると以降の全体に適用され、format 内部に記述するとその時点以降のエンディアンに影響する。

適用範囲はフォーマットごとである。

```
config.endian.big
config.endian.little
config.endian.native
```

これらは定数として解釈され、input.endian に対する指定として使う。
エンディアンを指定したい場合はこれらの定数を使用するべきである

```
input.bit_order = bit_order
```

デフォルトのビットオーダーを指定する構文である。
エンディアンと同じように用いる

```
config.bit_order.msb
config.bit_order.lsb
```

config.bit_order.msb は msb から読み取られることを示し、
config.bit_order.lsb は lsb から読み取られることを示す。

```
a :Type(input = input.subrange(length,[offset]))
```

バイト単位の長さを指定する関数である。
length 引数でバイト長さを指定する。
decode で範囲の中のバイトが残れば失敗する(詳しくは[言語仕様](./language.md)の「範囲を区切ったフィールド」を参照)。
offset 引数はオプションで、範囲の始まりを指定する。decode を呼んだ位置を 0 とする(ファイルの先頭から呼べばファイルの先頭)。
入れ子の範囲の中でも、数え始めは同じである。
`x :T(input = data)` の中では、`data` の先頭を 0 とする(`data` の外は読めない)。
フィールドを読んだ後は、元の位置の続きから次のフィールドを読む。
範囲が入力の外に出れば decode は失敗する。長さが 0 でも、offset が入力の外なら失敗する。
length を `..` にすると、offset から入力の終わりまでが範囲になる(終わりの無い入力では戻らない)。
前にしか進めない入力(ソケットなど)では、読んだバイトを覚えておき、必要な所まで先に読む。
そのため decode の後、入力は最後のフィールドの終わりより先に進んでいることがある。
offset を指定したフィールドの encode は、まだ対応していないため必ず失敗する。

```
a :Type(input.align = bit)
```

bit ビットアラインを強制する
バイトアラインを強制したい場合は`強制したいバイト数*8`で指定する

```
a :Type(input.peek= true)
```

先読みのフィールド。decode は値を読むが、入力位置を進めない。次に来る物を見て、ある物と無い物を決める時に使う。

```brgen
format Extension:
    oid :Oid
    next :u8(input.peek = true)
    if next == 0x01:
        critical :Boolean      # next と同じバイトから始まる
    value :OctetString
```

- decode で、先読みするバイトが入力に足りなければ失敗する。範囲の中では、範囲の外のバイトは見ない。
- encode は先読みのフィールドを書かない。その代わり、次に書くフィールドの値が同じかを調べ、違えば失敗する。
  違うまま書くと、読んだ時に別の物になるバイト列ができるためである。
  この検査は速さのために外せる([実行モデル](./exec_model.md)の「先読みの値の検査」を参照)。
- 次に書くフィールドは、コードの生成の時に決める。決まらない形は生成が失敗する:
  - 先読みのフィールドの型は、バイトに揃った整数か、整数の列挙型である。配列、浮動小数点数、フォーマットは使えない。
  - 同じ文の並びの後ろに、次のフィールドが必ず要る。間に置けるのは、検査、`if`、`match`、宣言だけである。
    `if` の中のフィールドも次のフィールドになる。書かれないことのある `if` の後には、別のフィールドが要る。
    `match` は、全部の分岐がフィールドを持つか、どれも持たないかのどちらかで、持つ時は `..` の分岐も要る(`.. => error("...")` でよい)。
  - 次のフィールドは、幅、符号、バイト順が同じ整数(列挙型でもよい)か、そういうフィールドで始まるフォーマットである。
- そのため、末尾にあって省ける物は先読みでは書けない(後ろに何も無いと、読むバイトが無い)。
- `input.peek = false` は、何も書かないのと同じである。
- P4 (ebm2p4)、Kaitai (nast2kaitai)、Wirespec (nast2wirespec) は、先読みのフィールドを持つフォーマットを生成の時に断る。

```
input.offset
```

入力の現在位置を示す変数。
参照位置によって値が変わる

```
input.remain
```

入力の残りを示す変数。
参照位置によって値が変わる

```
input.get([Type],[length])
```

入力を読み取る関数。Custom フォーマットで使用する。
Type は型名(単一の識別子で表せる型のみ)分読み込むことを示す。省略すると u8 となる。
length は Type で示した型何個分かを示す。省略すると 1 となる。

length が静的に解決できて 1 の場合、Type 型の値を戻り値として返す。
length が動的か 2 以上の場合[]Type 型の値を戻り値として返す。

```
input.peek([Type],[length])
```

入力を読み取るが、位置を進めない。
他の点については`input.get`と同じである。

```
output.put(value)
```

値を出力する。Custom フォーマットで使用する。
value は任意の型の値をとることができる。

```
input.backward([length])
```

入力を length バイト読み戻す。
省略されると 1 バイト

```
config.export(..)
```

将来のために予約されている。

## プロパティ風ビルトイン関数

以下はビルトイン関数であるが特定の型の変数に対して`.`をつけてプロパティのようにアクセスする。

```
array_expr.length
```

配列型の変数の長さを取得する。

```
enum_var.is_defined
```

enum 型の変数がその enum 型で定義された範囲内かどうかを判定する。

# メタデータ

任意の式の一部ではない`config.<name list> = <value>`や`config.<name list>(<values>..)`でビルトイン指定されていない場合メタデータ構文として扱われる。なお、ビルトインの拡張などによって互換性が失われる可能性はあるが、大規模な変更のある場合には告知を行い、
またメジャーバージョンを変更することとする。
以下は例である。

```
config.cpp.namespace = "std"
```

この構文では C++の名前空間を指定する。「C++の名前空間を指定する」としているが、その扱いはジェネレーターの実装依存とする。ジェネレーターはこれを参照して名前空間を設定することが望ましいが、行わなくても良い。また、別の意味で捉えても良いが、少なくともドキュメントなどの形で利用者に示しておくべきである。「驚き最小の原則」に従っていれば問題はないだろう。
他にも例を示してみる。

```
config.go.package = "builder"
config.rust.crate = "builder"
```

これらのように言語固有の設定の場合は`config.<lang>.<setting>`の形でジェネレーター実装者は受け入れるとよいだろう。
ジェネレータ間共通のメタデータについては[metadata](https://on-keyday.github.io/brgen/doc/docs/metadata)で述べる。
