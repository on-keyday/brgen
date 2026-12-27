---
title: "Setup"
weight: 1
# bookFlatSection: false
# bookToc: true
# bookHidden: false
# bookCollapseSection: false
# bookComments: false
# bookSearchExclude: false
---

# セットアップ

## バイナリをダウンロードする場合

- windows(x64),mac,linux(x64,arm),android(arm,termux,実験的)のビルド済みバイナリを配布しています
- 現在(2025/10/15)の最新バージョンは[v0.0.8](https://github.com/on-keyday/brgen/releases/tag/v0.0.8)です
  - バージョン update 頻度は今現在は作者の気分次第です。
- WebPlayground は常に main ブランチの最新版が反映されています
- VSCode 拡張で LSP サーバーを提供しています。現在は 上記リリースページ での提供です。
  - vscode 拡張とは別に各プラットフォーム向け実行ファイルをダウンロードしてください
  - .vscode/settings.json の"brgen-lsp.src2json"設定にダウンロードした中の tool/src2json(.exe)へのパスを指定してください。

TODO(on-keyday): apt-get,brew,winget 等への対応

## ソースコードからビルドする場合

1. [clang](https://releases.llvm.org/download.html),[ninja](https://github.com/ninja-build/ninja/releases),[cmake](https://cmake.org/download/),[go](https://go.dev/dl/)をダウンロードして、PATH 環境変数に設定してください。
2. `git clone https://github.com/on-keyday/brgen.git`を実行
3. `cd brgen`を実行
4. `python build.py native`を実行（`build.sh`/`build.bat` は `build.py` への薄いラッパーです）
5. `tool`ディレクトリに実行可能ファイルが入っていることを確認
6. `tool/src2json --version`でバージョンが確認できます(TODO(on-keyday):現在、プログラムのバージョンはリリースのバージョンと同期していません)
7. `cd rebrgen`を実行し、`python script/auto_setup.py`を実行（ビルドまで行います。2回目以降は`python script/build.py`）
8. `rebrgen/tool`ディレクトリに`ebmgen`と`ebm2<lang>`が入っていることを確認
9. `rebrgen`ディレクトリで次を実行すると、定義ファイルから Go のコードが生成されます(他の言語は`ebm2go`を`ebm2rust`などに置き換えます)

```bash
mkdir -p save
./tool/ebmgen -i ../example/udp.bgn -o save/udp.ebm
./tool/ebm2go -i save/udp.ebm -o save/udp.go
```

### internals

src2json,json2cpp2 は C++で書かれています。
brgen 及び json2go は Go 言語で書かれています。

C++の依存ライブラリとして https://github.com/on-keyday/utils.git を使用しています(ビルド時に自動でクローンされます)

またテスト用として [gtest](https://github.com/google/googletest)を使用しています。(ビルド時に同上)

`build.py`(及びそのラッパーである`build.sh`/`build.bat`)では内部で cmake と ninja を呼び出しています。

デフォルトのコンパイラは clang, clang++, gc(go compiler)です。

`build.py`の呼び出し前に`FUTILS_{C,CXX}_COMPILER`環境変数に C/C++コンパイラのパスを設定するとビルドの際にそのコンパイラを C/C++コンパイラとして使用するようになります。

`build.py`呼び出し前に`GO_COMPILER`環境変数に Go コンパイラのパスを設定するとビルドの際にそのコンパイラを Go コンパイラとして使用するようになります

現在デフォルトで json2rust や unictest で Rust を使ったビルドが行われます。
無効にしたい場合は`build.py`の`BRGEN_RUST_ENABLED`が`1`に設定されている箇所を`0`にしてください

cmptest は非推奨のため、デフォルトではビルドされません。必要な場合は環境変数`BRGEN_CMPTEST_ENABLED`を`1`に設定してビルドしてください。

### experimental

`S2J_USE_NETWORK`環境変数を`1`に設定してビルドすることで src2json を http 経由で利用できるようになるモードが使用できるようになります。
このモードを利用する際は初回ビルド時にクローンされる`utils`ディレクトリ内で`. build shared Release fnet`と`. build shared Release fnetserv`を実行して、`libfnet`と`libfnetserv`をビルドする必要があります。
現在、windows 環境では動く可能性が高いですが、他環境での動作は保証されません。

`S2J_LIB`環境変数を`1`に設定してビルドすることで src2json を共有ライブラリの形でビルドできます。
現在 MacOS(Darwin) 以外の環境ではデフォルトで有効化されています。
公開する関数は`libs2j_call`関数で引数に argc,argv,capability(利用機能の制限),io_callback,io_callback_data を取ります。詳しくはソースコードを御覧ください。
argc,argv は C 言語の main 関数に渡されるものと同じ要件に従ったものを渡してください(つまり argv[argc]==nullptr であることを要求します)
現在、windows 環境では動く可能性が高いですが、他環境での動作は保証されません。
