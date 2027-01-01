#!/bin/sh
# The check of wschat: build.sh (ASan + UBSan), then test/test.py. No network: the server listens on
# 127.0.0.1, on a port that the system chooses (-p 0), and the tests connect to it there.
# Needs rebrgen/tool/ebmgen and rebrgen/tool/ebm2c, clang and python3 (node for one case, skipped without it).
# Exit 0 if everything passed. It takes well under a minute.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
start=$(date +%s)
sh "$here/build.sh"
python3 "$here/test/test.py"
echo "ci.sh: passed in $(( $(date +%s) - start )) s"
