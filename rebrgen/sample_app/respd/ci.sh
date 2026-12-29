#!/usr/bin/env bash
# Generates, builds and tests respd. Needs mix, and ebmgen and ebm2elixir in rebrgen/tool (or EBM_TOOL_DIR).
# No network: there are no packages to fetch, and the tests talk to a free port of 127.0.0.1.
set -euo pipefail
cd "$(dirname "$0")"
export MIX_ENV=test
unset RESPD_PORT # without it the server takes a free port

tools=$(realpath "${EBM_TOOL_DIR:-../../tool}")
for tool in ebmgen ebm2elixir; do
    [ -x "$tools/$tool" ] || { echo "ci.sh: $tools/$tool is missing; build it first" >&2; exit 1; }
done

rm -rf gen _build/test # so that the code is that of the tools of now
mix compile --warnings-as-errors
mix format --check-formatted
mix test
