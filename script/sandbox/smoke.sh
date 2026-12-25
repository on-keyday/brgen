#!/bin/bash
# イメージ内の処理系を uid 1000・オフライン設定で一度ずつ動かす。
# イメージのビルド末尾で走る。通信を遮断したコンテナ内でも同じものを再実行できる:
#   bash /opt/sandbox-smoke.sh
set -eux
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export HOME="$work/home"
mkdir -p "$HOME" "$work"/{cpp,rust/src,scala,cs}

cd "$work/cpp"
cat > a.cpp <<'SRC'
#include <atomic>
#include <expected>
#include <format>
#include <string>
#include <unordered_map>
// notify_all と string のハッシュは libc++ の新しいランタイムにしか無い
// シンボルを参照する。ヘッダと libc++.so の版が食い違うとここで落ちる。
int main() {
    std::atomic_flag f;
    f.test_and_set();
    f.notify_all();
    std::unordered_map<std::string, int> m{{"a", 1}};
    if (m.count("a") != 1) return 1;
    std::expected<int, int> e = 0;
    return std::format("{}", *e) == "0" ? 0 : 1;
}
SRC
clang++ -std=c++23 -stdlib=libc++ a.cpp -o a -lc++abi
./a
printf '#include <vector>\nint main() { std::vector<int> v(1); return v[0]; }\n' > b.cpp
clang++ -std=c++20 -fsanitize=address b.cpp -o b
ASAN_OPTIONS=detect_leaks=0 ./b

cd "$work/rust"
cat > Cargo.toml <<'SRC'
[package]
name = "smoke"
version = "0.1.0"
edition = "2021"
[dependencies]
tokio = { version = "1", default-features = false, features = ["rt", "macros", "io-util"] }
SRC
echo 'fn main() {}' > src/main.rs
cargo build

cd "$work/scala"
echo 'object Main { def main(args: Array[String]): Unit = println("ok") }' > Main.scala
scala-cli --power run --server=false . --main-class Main --

cd "$work/cs"
cat > smoke.csproj <<'SRC'
<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <OutputType>Exe</OutputType>
    <TargetFramework>net8.0</TargetFramework>
  </PropertyGroup>
</Project>
SRC
echo 'class P { static void Main() { System.Console.WriteLine("ok"); } }' > P.cs
dotnet build -nologo -v quiet
dotnet bin/Debug/net8.0/smoke.dll

go version
test "$(go env GOPATH)" = /opt/gopath
test -w "$WUFFS_ROOT" && test -w "$WUFFS_ROOT/std"
command -v wuffs wuffsfmt wuffs-c
test -x "$HIKE_ROOT/hikec"
cmake --version
ninja --version
ccache --version
python --version
# 3.12 以降の f-string 文法 (rebrgen の unictest が使う)
for py in python python3; do test "$("$py" -c 'print(f"{"a\n".strip()}")')" = a; done
javac -version
ruby -e 'puts RUBY_VERSION'
zig version
node --version

# PHP と Lua は 64 bit 整数と pack が要る
test "$(php -r 'echo PHP_INT_SIZE, bin2hex(pack("J", 258));')" = 80000000000000102
test "$(lua5.4 -e 'io.write((string.pack(">I2", 258):byte(2)), math.ult(1, -1) and " ok" or "")')" = "2 ok"

mkdir -p "$work"/{swift,kotlin,dart}
cd "$work/swift"
cat > main.swift <<'SRC'
import Foundation
let d = Data([1, 2])
print(UInt16(d[0]) << 8 | UInt16(d[1]))
SRC
swiftc main.swift -o a
test "$(./a)" = 258

cd "$work/kotlin"
echo 'fun main() { println(258.toUShort()) }' > a.kt
kotlinc a.kt -include-runtime -d a.jar
test "$(java -jar a.jar)" = 258

cd "$work/dart"
cat > a.dart <<'SRC'
import 'dart:typed_data';
void main() => print(ByteData.sublistView(Uint8List.fromList([1, 2])).getUint16(0));
SRC
test "$(dart --disable-analytics run a.dart 2>/dev/null | tail -n 1)" = 258
