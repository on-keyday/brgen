#!/usr/bin/env bash
# Generates the code of example/bgp.bgn with ebm2cpp, builds bgp-speaker and its tests with ASan and UBSan,
# and runs the tests. Needs clang++ (C++20), futils (the headers of the generated code), and ebmgen and
# ebm2cpp in rebrgen/tool (or EBM_TOOL_DIR). No network: the tests use free ports of 127.0.0.1.
set -euo pipefail
cd "$(dirname "$0")"
here=$(pwd)
rebrgen=$(realpath ../..)

tools=$(realpath "${EBM_TOOL_DIR:-$rebrgen/tool}")
for tool in ebmgen ebm2cpp; do
    [ -x "$tools/$tool" ] || { echo "ci.sh: $tools/$tool is missing; build it first" >&2; exit 1; }
done

# futils: FUTILS_DIR, or FUTILS_DIR of rebrgen/build_config.json (relative to rebrgen), or brgen/utils
futils=${FUTILS_DIR:-}
if [ -z "$futils" ] && [ -f "$rebrgen/build_config.json" ]; then
    futils=$(python3 -c "import json,sys; print(json.load(open(sys.argv[1])).get('FUTILS_DIR',''))" "$rebrgen/build_config.json")
    [ -n "$futils" ] && [ "${futils#/}" = "$futils" ] && futils="$rebrgen/$futils"
fi
[ -n "$futils" ] || futils="$rebrgen/../utils"
[ -f "$futils/src/include/binary/reader.h" ] || { echo "ci.sh: futils is not at $futils (set FUTILS_DIR)" >&2; exit 1; }

# generate (from the tools of now; the generated code is not committed)
rm -rf gen build
mkdir -p gen build
"$tools/ebmgen" -i "$rebrgen/../example/bgp.bgn" -o build/bgp.ebm
"$tools/ebm2cpp" -i build/bgp.ebm -o gen/bgp.hpp

CXX=${CXX:-clang++}
flags=(-std=c++20 -O0 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
       -Wall -Wextra -Werror -isystem "$futils/src/include" -isystem gen)
# wire.cpp (the one that includes the generated code) takes most of the time: the others are built meanwhile
"$CXX" "${flags[@]}" -c src/wire.cpp -o build/wire.o & wire=$!
for f in src/speaker src/main test/test bench/bench; do
    "$CXX" "${flags[@]}" -c "$f.cpp" -o "build/$(basename "$f").o"
done
wait "$wire"
"$CXX" -fsanitize=address,undefined build/wire.o build/speaker.o build/test.o -o build/test -lpthread
"$CXX" -fsanitize=address,undefined build/wire.o build/speaker.o build/main.o -o build/bgp-speaker -lpthread
"$CXX" -fsanitize=address,undefined build/wire.o build/speaker.o build/bench.o -o build/bench -lpthread

export ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
build/test
build/bench 10000
# the program: speaker a waits, speaker b connects and announces 192.0.2.0/24, a shows it
out=$(mktemp -d)
pids=()
cleanup() { exec 3>&-; kill "${pids[@]}" 2>/dev/null || true; wait "${pids[@]}" 2>/dev/null || true; rm -rf "$out"; }
trap cleanup EXIT
mkfifo "$out/a.in"
exec 3<>"$out/a.in"
build/bgp-speaker --as 65001 --id 10.0.0.1 --peer b:0:65002:passive <&3 > "$out/a.txt" & pids+=($!)
for _ in $(seq 100); do grep -q listening "$out/a.txt" && break; sleep 0.05; done
a_port=$(sed -n 's/listening on 127.0.0.1://p' "$out/a.txt")
build/bgp-speaker --as 65002 --id 10.0.0.2 --peer a:"$a_port":65001 --announce 192.0.2.0/24 < /dev/null > "$out/b.txt" & pids+=($!)
found=
for _ in $(seq 50); do
    echo show >&3
    sleep 0.1
    if grep -q "^192.0.2.0/24 path \[65002\] from b" "$out/a.txt"; then found=1; break; fi
done
[ -n "$found" ] || { echo "ci.sh: the route did not come to a" >&2; cat "$out/a.txt" >&2; exit 1; }
echo "ci.sh: ok"
