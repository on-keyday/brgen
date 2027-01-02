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

# Ada / SPARK。証明器は 3 つとも単独で通し、証明できないものが失敗になることも見る。
mkdir -p "$work/ada"
cd "$work/ada"
cat > codec.ads <<'SRC'
with Interfaces; use Interfaces;
package Codec with SPARK_Mode is
   function Join (Hi, Lo : Unsigned_8) return Unsigned_16 is
     (Shift_Left (Unsigned_16 (Hi), 8) or Unsigned_16 (Lo))
   with Post => Join'Result = Unsigned_16 (Hi) * 256 + Unsigned_16 (Lo);
   function Next (X : Natural) return Natural is (X + 1) with Pre => X < 1000;
end Codec;
SRC
cat > main.adb <<'SRC'
with Ada.Text_IO; with Codec;
procedure Main is
begin
   Ada.Text_IO.Put_Line (Codec.Join (1, 2)'Image);
end Main;
SRC
gnatmake -q main.adb -o a
test "$(./a)" = " 258"
echo 'project Smoke is for Main use ("main.adb"); for Object_Dir use "obj"; end Smoke;' > smoke.gpr
gprbuild -q -p -P smoke.gpr
test "$(./obj/main)" = " 258"
gnatprove -P smoke.gpr -u codec.ads --prover=cvc5 -f --level=2 --checks-as-errors=on
# 証明器が起動できなくても gnatprove は「証明できなかった」としか言わないので、1 つずつ
# 別の題材 (どの証明器にも易しいもの) で通す。
cat > easy.ads <<'SRC'
package Easy with SPARK_Mode is
   function Next (X : Integer) return Integer is (X + 1)
   with Pre => X > 0 and X < 1000, Post => Next'Result > X;
end Easy;
SRC
for p in cvc5 z3 altergo; do
    gnatprove -P smoke.gpr -u easy.ads --prover="$p" -f --level=1 --checks-as-errors=on
done
sed -i 's/ with Pre => X < 1000//' codec.ads
if gnatprove -P smoke.gpr -u codec.ads -f --level=1 --checks-as-errors=on; then exit 1; fi
# C / C++ は GNAT の gcc に変わっていない
test "$(command -v gcc)" = /usr/bin/gcc

# Erlang / Elixir
mkdir -p "$work"/{beam,ocaml,nim,d,odin,julia,sv}
cd "$work/beam"
printf '%s\n' '-module(a).' '-export([main/0]).' 'main() -> <<X:16/big>> = <<1,2>>, io:format("~p", [X]).' > a.erl
erlc a.erl
test "$(erl -noshell -s a main -s init stop)" = 258
echo '<<x::16>> = <<1, 2>>; IO.puts(x)' > a.exs
test "$(elixir a.exs 2>&1)" = 258
mix new demo >/dev/null
(cd demo && mix test 2>&1 | tail -n 3)

# OCaml
cd "$work/ocaml"
echo 'let () = Printf.printf "%d" (Bytes.get_uint16_be (Bytes.of_string "\001\002") 0)' > a.ml
ocamlfind ocamlopt -package unix -linkpkg a.ml -o a
test "$(./a)" = 258
ocamlfind ocamlc -package str -linkpkg a.ml -o b
test "$(./b)" = 258

# Nim / D / Odin
cd "$work/nim"
echo 'echo (1u16 shl 8) or 2u16' > a.nim
nim c --hints:off -o:a a.nim
test "$(./a)" = 258
cd "$work/d"
echo 'import std.stdio, std.bitmanip; void main() { ubyte[] b = [1, 2]; writeln(b.read!ushort); }' > a.d
ldc2 -of=a a.d
test "$(./a)" = 258
cd "$work/odin"
printf '%s\n' 'package main' 'import "core:fmt"' 'import "core:encoding/endian"' \
    'main :: proc() { v, _ := endian.get_u16([]byte{1, 2}, .Big); fmt.println(v) }' > a.odin
odin build a.odin -file -out:a
test "$(./a)" = 258

# Julia
cd "$work/julia"
echo 'using Test; @test ntoh(reinterpret(UInt16, UInt8[1, 2])[1]) == 258; print("ok")' > a.jl
test "$(julia --startup-file=no a.jl)" = ok

# SystemVerilog。Icarus は '{hi: ..} のような名前付きの代入パターンを受け付けない。
cd "$work/sv"
cat > a.sv <<'SRC'
module a;
  typedef struct packed { logic [7:0] hi, lo; } pair_t;
  pair_t p;
  initial begin
    p.hi = 8'd1;
    p.lo = 8'd2;
    #1 $display("%0d", {p.hi, p.lo});
    $finish;
  end
endmodule
SRC
verilator --binary -j 2 a.sv >/dev/null
./obj_dir/Va | grep -qx 258
iverilog -g2012 -o a.vvp a.sv
vvp a.vvp | grep -qx 258

# Kaitai Struct。同じ .ksy を 4 言語に出し、runtime 付きで動かす。
mkdir -p "$work"/kaitai/{java,go/pair} "$work"/wirespec/rust/src
cd "$work/kaitai"
cat > pair.ksy <<'SRC'
meta:
  id: pair
  endian: be
seq:
  - id: value
    type: u2
SRC
printf '\001\002' > in.bin
kaitai-struct-compiler -t python pair.ksy
kaitai-struct-compiler -t ruby pair.ksy
test "$(python -c 'from pair import Pair; print(Pair.from_file("in.bin").value)')" = 258
test "$(ruby -I. -e 'require "pair"; puts Pair.from_file("in.bin").value')" = 258
ksc -t java --outdir java pair.ksy
echo 'class Main { public static void main(String[] a) throws Exception { System.out.println(Pair.fromFile("in.bin").value()); } }' > java/Main.java
javac -cp /opt/kaitai/kaitai-struct-runtime.jar -d java/out $(find java -name '*.java')
test "$(java -cp java/out:/opt/kaitai/kaitai-struct-runtime.jar Main)" = 258
ksc -t go --go-package pair --outdir go pair.ksy
find go -name pair.go -not -path 'go/pair/*' -exec mv {} go/pair/ \;
cp /opt/kaitai/go/go.mod /opt/kaitai/go/go.sum go/
cat > go/main.go <<'SRC'
package main

import (
	"fmt"
	"os"

	"example/pair"

	"github.com/kaitai-io/kaitai_struct_go_runtime/kaitai"
)

func main() {
	f, err := os.Open("../in.bin")
	if err != nil {
		panic(err)
	}
	p := pair.NewPair()
	if err := p.Read(kaitai.NewStream(f), p, p); err != nil {
		panic(err)
	}
	fmt.Println(p.Value)
}
SRC
test "$(cd go && go run .)" = 258

# WireSpec。C と Rust に出し、runtime 付きで動かす。
cd "$work/wirespec"
printf '%s\n' '@endian big' 'module pair' 'packet Pair { value: u16 }' > pair.wspec
wirespec check pair.wspec
if printf 'module bad\npacket Bad { value: nosuch }\n' > bad.wspec && wirespec check bad.wspec; then exit 1; fi
wirespec compile pair.wspec -t c -o c
wirespec compile pair.wspec -t rust -o rust/src
cat > c/main.c <<'SRC'
#include <stdio.h>
#include "pair.h"
int main(void) {
    const uint8_t in[] = {1, 2};
    uint8_t out[2];
    pair_pair_t p;
    size_t n = 0;
    if (pair_pair_parse(in, sizeof in, &p, &n) != WIRESPEC_OK || n != 2) return 1;
    if (pair_pair_serialize(&p, out, sizeof out, &n) != WIRESPEC_OK || out[1] != 2) return 1;
    printf("%d\n", p.value);
    return 0;
}
SRC
clang -std=c11 -Wall -I /opt/wirespec/runtime c/main.c c/pair.c -o c/a
test "$(./c/a)" = 258
cat > rust/Cargo.toml <<'SRC'
[package]
name = "smoke"
version = "0.1.0"
edition = "2021"
[dependencies]
wirespec-rt = { path = "/opt/wirespec/crates/wirespec-rt" }
SRC
cat > rust/src/main.rs <<'SRC'
mod pair;
fn main() {
    let p = pair::Pair::parse(&mut wirespec_rt::Cursor::new(&[1, 2])).unwrap();
    println!("{}", p.value);
}
SRC
test "$(cd rust && cargo run -q)" = 258
# 状態機械の検証は内蔵の model checker で動く (TLC の jar は要らない)
cat > sm.wspec <<'SRC'
module sm
@verify(bound = 2)
state machine Conn {
    state Open { n: u8 }
    state Closed [terminal]
    initial Open
    transition Open -> Closed { on close }
    verify NoDeadlock
    verify AllReachClosed
}
SRC
wirespec verify sm.wspec -o tla

# z3 の Python module。解が 1 つの式を解き、成り立たない式が unsat になることも見る。
python3 - <<'SRC'
import z3
hi, lo = z3.BitVecs("hi lo", 8)
s = z3.Solver()
s.add(z3.Concat(hi, lo) == 258)
assert s.check() == z3.sat
assert (s.model()[hi].as_long(), s.model()[lo].as_long()) == (1, 2)
s.add(lo == 3)
assert s.check() == z3.unsat
SRC

# P4。header 1 つの program を通し、pcap ファイルの packet を simple_switch に流す。
# 入力の pcap は、packet を入れない port にも要る (無いと理由を言わずに終了する)。
# simple_switch は入力を読み終えても終わらないので、出力が揃ったら止める。
mkdir -p "$work/p4"
cd "$work/p4"
cat > pair.p4 <<'SRC'
#include <core.p4>
#include <v1model.p4>
header pair_t { bit<8> hi; bit<8> lo; }
struct headers { pair_t pair; }
struct metadata { }
parser P(packet_in b, out headers h, inout metadata m, inout standard_metadata_t s) {
    state start { b.extract(h.pair); transition accept; }
}
control V(inout headers h, inout metadata m) { apply { } }
control I(inout headers h, inout metadata m, inout standard_metadata_t s) {
    apply {
        bit<8> t = h.pair.hi;
        h.pair.hi = h.pair.lo;
        h.pair.lo = t;
        s.egress_spec = 1;
    }
}
control E(inout headers h, inout metadata m, inout standard_metadata_t s) { apply { } }
control C(inout headers h, inout metadata m) { apply { } }
control D(packet_out b, in headers h) { apply { b.emit(h.pair); } }
V1Switch(P(), V(), I(), E(), C(), D()) main;
SRC
p4test pair.p4
if sed 's/bit<8> t/bit<9> t/' pair.p4 > bad.p4 && p4test bad.p4; then exit 1; fi
p4c-bm2-ss --arch v1model -o pair.json pair.p4
python3 - <<'SRC'
import struct
packets = {"port0": [bytes([1, 2, 9])], "port1": []}
for port, sent in packets.items():
    with open(port + "_in.pcap", "wb") as f:
        f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for p in sent:
            f.write(struct.pack("<IIII", 0, 0, len(p), len(p)) + p)
SRC
simple_switch --use-files 0 -i 0@port0 -i 1@port1 pair.json > switch.log 2>&1 &
switch=$!
for _ in $(seq 100); do
    if [ "$(stat -c %s port1_out.pcap 2>/dev/null || echo 0)" -ge 43 ]; then break; fi
    sleep 0.1
done
kill "$switch" || true
wait "$switch" || true
# pcap の file header 24 byte と packet header 16 byte の後ろが中身
test "$(tail -c +41 port1_out.pcap | od -An -tx1 | tr -d ' \n')" = 020109 || { cat switch.log; exit 1; }
p4testgen --target bmv2 --arch v1model --test-backend STF --max-tests 1 --out-dir gen pair.p4
test -n "$(find gen -name '*.stf' -size +0)"
