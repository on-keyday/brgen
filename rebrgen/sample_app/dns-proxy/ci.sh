#!/usr/bin/env bash
# Generates, builds and tests dns-proxy. Needs Go 1.24 or later, dig (e2e.sh), and ebmgen and ebm2go in
# rebrgen/tool (or EBMGEN / EBM2GO). No network: the servers listen on loopback, and there are no
# modules to fetch.
set -euo pipefail
cd "$(dirname "$0")"

tool_dir=$(realpath ../../tool)
export EBMGEN=${EBMGEN:-$tool_dir/ebmgen}
export EBM2GO=${EBM2GO:-$tool_dir/ebm2go}
for tool in "$EBMGEN" "$EBM2GO"; do
    [ -x "$tool" ] || { echo "ci.sh: $tool is missing; build it first" >&2; exit 1; }
done
command -v dig > /dev/null || { echo "ci.sh: dig is missing (dnsutils)" >&2; exit 1; }

rm -rf bin internal/dnsmsg/dns.gen.go internal/dnsmsg/dns.ebm
./build.sh # generates internal/dnsmsg/dns.gen.go, go vet, builds bin/
go test ./...
./e2e.sh
