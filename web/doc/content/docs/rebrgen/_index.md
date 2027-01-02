---
title: "EBM / rebrgen"
weight: 10
bookCollapseSection: true
---

{{< hint info >}}
このセクションのドキュメントは AI (Claude) によって生成・整理されたものです。内容に誤りがある場合は [GitHub Issue](https://github.com/on-keyday/brgen/issues) で報告してください。
{{< /hint >}}

# EBM / rebrgen

**rebrgen** は brgen の AST-to-IR-to-Code パイプラインを実装するコードジェネレーター構築フレームワークです。
元々は独立リポジトリでしたが、現在は brgen リポジトリに統合されています (`rebrgen/` ディレクトリ)。

## アーキテクチャ概要

```
.bgn ファイル
    → [src2json] → brgen AST (JSON)
    → [ebmgen]   → Extended Binary Module (EBM)
    → [ebm2<lang>] → ターゲット言語コード
```

EBM (Extended Binary Module) はグラフベースの中間表現 (IR) で、ステートメント・式・型などのオブジェクトをIDで参照する集中テーブル方式を採用しています。

## ドキュメント一覧

| ページ | 内容 |
|--------|------|
| [Overview]({{< relref "overview" >}}) | プロジェクト概要・EBM の設計思想 |
| [ebmgen / ebmcodegen]({{< relref "ebmgen" >}}) | ツールの使い方・CLI リファレンス |
| [Visitor Hooks]({{< relref "hooks" >}}) | コード生成ロジックの実装方法 |
| [Testing]({{< relref "testing" >}}) | unictest による自動テスト |
| [Script Reference]({{< relref "scripts" >}}) | ビルド・生成スクリプト一覧 |
| [EBM API Reference]({{< relref "ebm_api" >}}) | EBM Magic Access Path リファレンス |
| [ebmcodegen 内部アーキテクチャ]({{< relref "ebmcodegen_internals" >}}) | ebmcodegen のソースコード構造と生成メカニズム |
| [C の出力を使う]({{< relref "c_output" >}}) | ebm2c が書く code の使い方 |
| [C++ の出力を使う]({{< relref "cpp_output" >}}) | namespace、失敗の種類、`BRGEN_ERROR_DETAIL` |
| [Elixir の出力を使う]({{< relref "elixir_output" >}}) | ebm2elixir が書く code の使い方 |
| [OCaml の出力を使う]({{< relref "ocaml_output" >}}) | ebm2ocaml が書く code の使い方 |
| [Nim の出力を使う]({{< relref "nim_output" >}}) | ebm2nim が書く code の使い方 |
| [D の出力を使う]({{< relref "d_output" >}}) | ebm2d が書く code の使い方 |
| [Odin の出力を使う]({{< relref "odin_output" >}}) | ebm2odin が書く code の使い方 |
| [SystemVerilog の出力を使う]({{< relref "systemverilog_output" >}}) | ebm2systemverilog が書く検証用の code の使い方、生成できない .bgn |
| [Python と Ruby の出力を使う]({{< relref "python_ruby_output" >}}) | 失敗の扱い (`BgnError`) |
| [Ada の出力を使う]({{< relref "ada_output" >}}) | `ebm2ada` の使い方、`Status`、証明の範囲、できない事 |
| [LLVM の出力を使う]({{< relref "llvm_output" >}}) | `ebm2llvm` の呼び方、union の tag と `--omit-union-tag` |
| [Current Status]({{< relref "status" >}}) | 開発状況・各言語ジェネレーターの成熟度 |
