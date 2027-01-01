#!/usr/bin/env bash
# Generates, builds and tests pcapstat. Needs cargo, Python 3, and ebmgen and ebm2rust in rebrgen/tool
# (or BRGEN_TOOL_DIR). No network: there are no crates to fetch.
set -euo pipefail
cd "$(dirname "$0")"

BRGEN_TOOL_DIR=$(realpath "${BRGEN_TOOL_DIR:-../../tool}")
export BRGEN_TOOL_DIR
for tool in ebmgen ebm2rust; do
    [ -x "$BRGEN_TOOL_DIR/$tool" ] || { echo "ci.sh: $BRGEN_TOOL_DIR/$tool is missing; build it first" >&2; exit 1; }
done

cargo build --release --offline
cargo test --release --offline
# the files of mkpcap, read by a script that uses none of the generated code
target/release/mkpcap target/sample.pcap --sessions 20 --tunnels 1
python3 tests/check_sample.py target/sample.pcap
