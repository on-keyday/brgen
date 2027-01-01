#!/bin/sh
# Builds wschat: makes the C code from example/websocket.bgn, then the server and the client.
#   sh build.sh            ASan + UBSan (LeakSanitizer comes with ASan on Linux)
#   SAN= sh build.sh       without the sanitizers, -O2
# Needs rebrgen/tool/ebmgen and rebrgen/tool/ebm2c (python script/build.py), and clang.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
rebrgen=$(cd "$here/../.." && pwd)
tool=${TOOL_DIR:-$rebrgen/tool}
export LD_LIBRARY_PATH="$tool${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
gen=$here/gen
out=$here/out
mkdir -p "$gen" "$out"

"$tool/ebmgen" -i "$rebrgen/../example/websocket.bgn" -o "$gen/websocket.ebm"
# the declarations, for every file that uses Frame
"$tool/ebm2c" -i "$gen/websocket.ebm" --output-mode=header -o "$gen/websocket.h" >/dev/null
# the definitions: compiled once, as gen/websocket_impl.c; it includes websocket.h itself
"$tool/ebm2c" -i "$gen/websocket.ebm" --output-mode=source --include-header=websocket.h -o "$gen/websocket_impl.c" >/dev/null

CC=${CC:-clang}
SAN=${SAN-"-fsanitize=address,undefined -fno-omit-frame-pointer"}
if [ -n "$SAN" ]; then OPT="-O1 -g"; else OPT="-O2"; fi
# src/ebm_config.h: the macros for the generated code, before its defaults
CFLAGS="-std=c11 -D_GNU_SOURCE $OPT -Wall -Wextra $SAN -I$gen -I$here/src -DEBM_C_CONFIG_HEADER=\"ebm_config.h\""
$CC $CFLAGS -c "$gen/websocket_impl.c" -o "$out/frame.o"
for f in wsio server client; do
    $CC $CFLAGS -c "$here/src/$f.c" -o "$out/$f.o"
done
$CC $SAN "$out/frame.o" "$out/wsio.o" "$out/server.o" -o "$out/wschat-server"
$CC $SAN "$out/frame.o" "$out/wsio.o" "$out/client.o" -o "$out/wschat-client"
echo "built $out/wschat-server $out/wschat-client"
