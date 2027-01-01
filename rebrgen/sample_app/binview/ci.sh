#!/usr/bin/env bash
# Generates, builds and tests binview. Needs Node.js 22.18 or later, and ebmgen and ebm2ts in rebrgen/tool
# (or EBM_TOOL_DIR). No network: there are no packages to fetch.
set -euo pipefail
cd "$(dirname "$0")"

EBM_TOOL_DIR=$(realpath "${EBM_TOOL_DIR:-../../tool}")
export EBM_TOOL_DIR
for tool in ebmgen ebm2ts; do
    [ -x "$EBM_TOOL_DIR/$tool" ] || { echo "ci.sh: $EBM_TOOL_DIR/$tool is missing; build it first" >&2; exit 1; }
done

node build.mjs # removes gen and dist first
node --test
