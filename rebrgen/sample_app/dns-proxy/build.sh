#!/bin/bash
# Generates the DNS message code from example/dns.bgn and builds the programs into bin/.
#   EBMGEN / EBM2GO: the tools (default: rebrgen/tool/ebmgen and ebm2go)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
rebrgen=$(cd "$here/../.." && pwd)
EBMGEN=${EBMGEN:-$rebrgen/tool/ebmgen}
EBM2GO=${EBM2GO:-$rebrgen/tool/ebm2go}
export LD_LIBRARY_PATH="$rebrgen/tool${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
out=$here/internal/dnsmsg
"$EBMGEN" -i "$rebrgen/../example/dns.bgn" -o "$out/dns.ebm" > /dev/null
"$EBM2GO" -i "$out/dns.ebm" --package=dnsmsg -o "$out/dns.gen.go" > /dev/null
cd "$here"
go vet ./...
go build -o bin/ ./cmd/...
echo "built: bin/dns-proxy bin/dnsq"
