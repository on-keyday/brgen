#!/bin/bash
# Runs bin/quic-echo as a server and a client on 127.0.0.1: a message, streams of random bytes,
# a bad path both ways (drop, reorder, corrupt), and a client that does not trust the server.
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d)
trap 'kill $(jobs -p) 2> /dev/null || true; rm -rf "$work"' EXIT

start() { # start <name> [server flags]: starts a server, sets port
    local name=$1
    shift
    bin/quic-echo server -addr 127.0.0.1:0 -cert "$work/$name.pem" -duration 50s "$@" 2> "$work/$name.log" &
    for _ in $(seq 100); do
        port=$(sed -n 's/.*listening on 127.0.0.1:\([0-9]*\).*/\1/p' "$work/$name.log")
        [ -n "$port" ] && return
        sleep 0.05
    done
    echo "e2e: the server $name did not start" >&2
    cat "$work/$name.log" >&2
    exit 1
}

start plain
got=$(bin/quic-echo client -addr "127.0.0.1:$port" -ca "$work/plain.pem" hello over QUIC)
[ "$got" = "hello over QUIC" ] || { echo "e2e: message: got '$got'" >&2; exit 1; }
echo "ok: message"
bin/quic-echo client -addr "127.0.0.1:$port" -ca "$work/plain.pem" -streams 4 -size 200000 > "$work/streams.out"
[ "$(grep -c 'bytes echoed' "$work/streams.out")" = 4 ] || { cat "$work/streams.out" >&2; exit 1; }
echo "ok: 4 streams of 200000 bytes"

start bad -drop 0.1 -reorder 0.1 -corrupt 0.05 -seed 7
bin/quic-echo client -addr "127.0.0.1:$port" -ca "$work/bad.pem" -streams 2 -size 100000 \
    -drop 0.1 -reorder 0.1 -corrupt 0.05 -seed 8 > "$work/bad.out"
[ "$(grep -c 'bytes echoed' "$work/bad.out")" = 2 ] || { cat "$work/bad.out" >&2; exit 1; }
echo "ok: 2 streams of 100000 bytes over a bad path both ways"

# the certificate of the first server is not the one of the second
if bin/quic-echo client -addr "127.0.0.1:$port" -ca "$work/plain.pem" -timeout 10s > /dev/null 2> "$work/untrusted.err"; then
    echo "e2e: a client that does not trust the server echoed" >&2
    exit 1
fi
grep -q "certificate" "$work/untrusted.err" || { cat "$work/untrusted.err" >&2; exit 1; }
echo "ok: an untrusted server is refused ($(head -c 120 "$work/untrusted.err"))"
