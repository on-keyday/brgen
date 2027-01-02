---
title: "Current Status"
weight: 7
---

{{< hint info >}}
このドキュメントは AI (Claude) によって `rebrgen/docs/en/current_status.md` (2026-02 時点のスナップショット) を元に生成されたものです。実際の状態と乖離している可能性があります。最新状況は git log やソースコードで確認してください。
{{< /hint >}}

# Current Status

## 開発フェーズ

コアパイプライン (AST → EBM IR → ターゲットコード) は稼働中です。命名・冗長コードの整理は後回しにして機能を優先しており、言語ジェネレーターのカバレッジ拡大とデフォルトビジターへの処理集約が現在の主な作業となっています。

現状のカバレッジについてはこちらを参照してください

https://on-keyday.github.io/brgen/unictest-results/

## 言語ジェネレーターの構成

### フック階層の仕組み

言語固有のフックファイル数は実装の完全性を**直接示すものではありません**。フレームワークには3段階のフォールバック (`__has_include` ベース) があります:

1. 言語固有オーバーライド (`visitor/<Hook>_class.hpp`)
2. DSL 生成オーバーライド (`visitor/dsl/<Hook>_dsl.hpp`)
3. デフォルトフォールバック (`ebmcodegen/default_codegen_visitor/visitor/<Hook>.hpp`)

デフォルトフォールバックが多くのフックを実装しているため、後から追加された言語ジェネレーターほど固有フックが少なく、デフォルトへの依存度が高い傾向があります。固有フックが少ない = 未完成ではありません。

### コンパイル型ジェネレーター (`src/ebmcg/`)

| ジェネレーター | 備考                                                                        |
| -------------- | --------------------------------------------------------------------------- |
| `ebm2rust`     | 最初期。型システムのオーバーライドが多い                                    |
| `ebm2c`        | C のマクロベース I/O システムとヘッダーオンリー生成のため独自ロジックが多い |
| `ebm2python`   | DSL サンプルファイルあり (`dsl_sample/`)                                    |
| `ebm2p4`       | P4 ネットワーク言語                                                         |
| `ebm2go`       | 最近追加。デフォルトレイヤーを最大限活用                                    |
| `ebm2zig`      | Zig                                                                         |
| `ebm2llvm`     | LLVM IR                                                                     |
| `ebm2z3`       | Z3 SMT ソルバー                                                             |
| `ebm2lua`      | Lua 5.3 以降 (LuaJIT と Lua 5.1 は対象外)。`[n]u8` は Lua の文字列         |
| `ebm2php`      | PHP 8.1 以降。`[n]u8` は PHP の文字列。enum は backed enum                  |
| `ebm2cpp`      | C++20 の header ([使い方]({{< relref "cpp_output" >}})) |
| `ebm2csharp`   | C#                                                                          |
| `ebm2java`     | Java                                                                        |
| `ebm2scala`    | Scala                                                                       |
| `ebm2ts`       | TypeScript                                                                  |
| `ebm2ruby`     | Ruby                                                                        |
| `ebm2swift`    | Swift 5.5 以降。field は幅どおりの型 (u24 は UInt32)、式の中の整数は Int。既知の制限: `a = a` (自分への代入) は swiftc が error にする |
| `ebm2kotlin`   | Kotlin 1.5 以降 (JVM)。field は幅どおりの型 (UByte など、u24 は UInt)、式の中の整数は Long。u8 の配列は ByteArray、ほかの配列は MutableList で要素は box される |
| `ebm2dart`     | Dart 3.3 以降。整数はすべて int (64 bit、u64 は bit のまま持ち 2^63 以上は負)。dart2js では decode / encode が UnsupportedError (dart2wasm と native は可)。u8 の配列は Uint8List |
| `ebm2elixir`   | Elixir 1.20。値は struct で、decode / encode は `{:ok, …}` か `{:error, error}` を返す。bytes は binary、ほかの配列は list、union は `arm` を持つ map。decode した bytes は入力の一部を指す (`--copy-bytes` で複製する) |
| `ebm2ada`      | Ada 2022 (GNAT 16.1 で確認)。値はすべて複製される値で、失敗は `St : out Status`。SPARK の契約を出す ([使い方]({{< relref "ada_output" >}})) |
| `ebm2ocaml`    | OCaml 4.14 以降 (5.5.2 で確認。4.14 は使う標準 library の @since から)。標準 library だけ。値は mutable な record で、decode / encode は `result` を返す (中は例外 `Bgn.Failed`)。62 bit 以下の整数は int、それより広いものは int64。u8 の配列は bytes、ほかの配列は array、union は variant |
| `ebm2nim`      | Nim 2.4.4 で確認。標準 library だけ。値は object で、decode / encode の失敗は例外 `BgnError`。field は幅どおりの型 (u24 は uint32)、式の中の整数は int64。固定長の配列は `array[N, T]`、ほかの配列は seq、union は腕を全部持つ object、自分を含む format は ref |
| `ebm2d`        | D (LDC 1.43.0 で確認)。生成した code は全部 `@safe`。値は struct で、decode / encode の失敗は例外 `BgnException`。field は幅どおりの型 (u24 は uint)、式の中の整数は long。固定長の配列は `T[N]`、ほかの配列は slice、union は腕を全部持つ struct、自分を含む format は pointer。`=` は slice と pointer を共有するので、写す所は `bgnCopy` ([使い方]({{< relref "d_output" >}})) |
| `ebm2odin`     | Odin (dev-2026-12 で確認)。1 つの file を 1 つの package に置く。値は struct で、decode / encode は `nil` と比べられる `Error` を最後に返す。可変の配列は `[dynamic]T`、分岐の field は `union`、自分を含む format は pointer。値は中の memory を全部持ち、`destroy_X` で消す。写す所は `clone_X` ([使い方]({{< relref "odin_output" >}})) |
| `ebm2systemverilog` | SystemVerilog の検証用の形 (testbench で使う class と queue。合成はできない)。Verilator 5.054 で確認 (`--binary` は 5.002 以降)。format は `BgnAny` の子の class、可変長の配列は queue、失敗は `BgnError` の handle を返す (成功は `null`)。f16 と、byte に揃わない bit の書き込みはまだ無い ([使い方]({{< relref "systemverilog_output" >}})) |
| `ebm2wuffs`    | Wuffs                                                                       |
| `ebm2hike`     | Hike                                                                        |

### インタープリター型ジェネレーター (`src/ebmip/`)

| ジェネレーター | 備考                                                                                                                  |
| -------------- | --------------------------------------------------------------------------------------------------------------------- |
| `ebm2rmw`      | `default_interpret_visitor` ベース。テキスト出力ではなく `Instruction` オブジェクトを生成する根本的に異なるアプローチ |
| `ebm2json`     | EBM の JSON 出力                                                                                                      |
| `ebm2ascii`    | フォーマットのビット配置の図 (`--format ascii`) または表 (`--format table`)                                                             |

## コアフレームワークの状況

### EBM IR (`src/ebm/`)

- グラフ構造の IR。5つの集中テーブル (Identifier, String, Type, Statement, Expression)
- 参照は QUIC スタイルの Varint でエンコード。エイリアステーブル (`aliases`/`RefAlias`) で識別子・型・式の別名を管理
- 段階的な IO 低レベル化をサポート
- union 型・複合フィールド・デバッグソース位置のプロパティシステム

### ebmgen — AST → EBM 変換 (`src/ebmgen/`)

- 動作中のパイプライン: convert → add_files → トランスフォームパス (詳細は [Overview]({{< relref "overview" >}}) 参照) → finalize
- インタラクティブデバッガーと XPath 風クエリエンジンが稼働中
- 既知の未実装部分:
  - `expression.cpp`: 複雑な型変換 (ARRAY, VECTOR, STRUCT, RECURSIVE_STRUCT)
  - `expression.cpp`: 共通型推論はベストエフォート
  - `encode.cpp` / `decode.cpp`: 一部の引数処理が未完成
  - `statement.cpp`: 厳密な状態変数解析が未実装
  - `bit_holder.cpp`: struct 型マッピングが未完成

### ebmcodegen — メタジェネレーター (`src/ebmcodegen/`)

- 旧来の `#if __has_include` システムと新しいクラスベースシステムが共存
- クラスベースシステム: 7段階フック優先順位、before/after with hijack、IDE オートコンプリート
- `class_based.cpp` が最大の単一ソースファイル (~2000行)
- 既知の問題: CRTP を含むケースで `HasVisitor` concept が一部コンパイラーで正しく動作しない (マクロ回避策あり)

## ビルドと CI

- CMake 3.25+ / Ninja / Clang C++23
- ネイティブと Web (Emscripten/WASM) の2モード
- 自動生成の `main.cpp` は各言語で ~4MB、`codegen.hpp` は ~400KB (ビルド時間に影響)
- CI は Ubuntu のみ。Windows は開発環境だが CI 未対応

## 既知の技術的負債

1. **大きな自動生成ファイル**: `main.cpp` (~4MB) と `codegen.hpp` (~400KB) がビルド時間と IDE パフォーマンスに影響
2. **コンパイラー固定**: `clang++` のみサポート。GCC/MSVC 非対応
3. **Bootstrap の循環性**: `extended_binary_module.bgn` 変更時は慎重な多段階リビルドが必要 (`CODEGEN_ONLY=1` 参照)
4. **Windows CI なし**: 開発は Windows で行われるが CI テストは Ubuntu のみ
