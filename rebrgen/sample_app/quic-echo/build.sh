#!/bin/bash
# Generates the QUIC packet, frame and transport parameter code from example/quic_*.bgn and builds
# the program into bin/.
#   EBMGEN / EBM2GO: the tools (default: rebrgen/tool/ebmgen and ebm2go)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
rebrgen=$(cd "$here/../.." && pwd)
EBMGEN=${EBMGEN:-$rebrgen/tool/ebmgen}
EBM2GO=${EBM2GO:-$rebrgen/tool/ebm2go}
export LD_LIBRARY_PATH="$rebrgen/tool${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
gen() { # gen <.bgn in example/> <package> [ebmgen flags]
    local src=$1 pkg=$2 out=$here/internal/gen/$2
    shift 2
    "$EBMGEN" -i "$rebrgen/../example/$src" -o "$out/$pkg.ebm" "$@" > /dev/null
    "$EBM2GO" -i "$out/$pkg.ebm" --package="$pkg" -o "$out/$pkg.gen.go" > /dev/null
    rm "$out/$pkg.ebm"
}
gen quic_packet.bgn qpacket
gen quic_frame.bgn qframe
gen quic_transport_parameter.bgn qtp
cd "$here"
go vet ./...
go build -o bin/ ./cmd/...
echo "built: bin/quic-echo"
