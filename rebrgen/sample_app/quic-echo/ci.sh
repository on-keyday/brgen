#!/usr/bin/env bash
# Generates, builds and tests quic-echo. Needs Go 1.24 or later, and ebmgen and ebm2go in
# rebrgen/tool (or EBMGEN / EBM2GO). No network: the server listens on 127.0.0.1, and there are
# no modules to fetch.
set -euo pipefail
cd "$(dirname "$0")"

tool_dir=$(realpath ../../tool)
export EBMGEN=${EBMGEN:-$tool_dir/ebmgen}
export EBM2GO=${EBM2GO:-$tool_dir/ebm2go}
for tool in "$EBMGEN" "$EBM2GO"; do
    [ -x "$tool" ] || { echo "ci.sh: $tool is missing; build it first" >&2; exit 1; }
done

rm -rf bin internal/gen/*/*.gen.go
./build.sh # generates internal/gen/*/*.gen.go, go vet, builds bin/
go test ./...
./e2e.sh
