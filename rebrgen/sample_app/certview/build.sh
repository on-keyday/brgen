#!/bin/sh
# gen/X509.java from bgn/, and the classes in out/
set -eu
cd "$(dirname "$0")"
tools=$(cd "${EBM_TOOL_DIR:-../../tool}" && pwd)
export LD_LIBRARY_PATH="$tools${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
mkdir -p gen
"$tools/ebmgen" -i bgn/x509.bgn -o gen/x509.ebm
"$tools/ebm2java" -i gen/x509.ebm --class-name=X509 -o gen/X509.java
rm -rf out
javac -d out gen/X509.java
javac -Xlint:all,-serial -Werror -cp out -d out src/*.java
