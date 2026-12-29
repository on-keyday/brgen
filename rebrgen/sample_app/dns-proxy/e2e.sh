#!/bin/bash
# End-to-end check with dig: a dns-proxy with zones/local.zone forwarding to a second
# dns-proxy with zones/upstream.zone (the stand-in upstream). Loopback only.
set -u
here=$(cd "$(dirname "$0")" && pwd)
cd "$here"
P=${PORT:-15353}
U=$((P + 1))
fail=0
pids=()
cleanup() { kill "${pids[@]}" 2>/dev/null; wait 2>/dev/null; }
trap cleanup EXIT
./bin/dns-proxy -q -listen 127.0.0.1:$U -zone zones/upstream.zone -cache 0 & pids+=($!)
./bin/dns-proxy -q -listen 127.0.0.1:$P -zone zones/local.zone -upstream 127.0.0.1:$U & pids+=($!)
sleep 0.5
d() { dig +nocookie +time=2 +tries=1 -p $P @127.0.0.1 "$@"; }
check() { # name, command output, pattern
	if grep -qE -- "$3" <<<"$2"; then echo "ok   $1"; else echo "FAIL $1"; echo "$2" | sed 's/^/     /'; fail=1; fi
}
check "zone A"              "$(d www.home.test +noall +answer)"            '^www\.home\.test\.\s+300\s+IN\s+A\s+127\.0\.0\.10$'
check "zone CNAME chain"    "$(d alias.home.test +noall +answer)"          '^www\.home\.test\.\s+300\s+IN\s+A'
check "zone NXDOMAIN"       "$(d nope.home.test)"                          'status: NXDOMAIN'
check "zone SOA in NXDOMAIN" "$(d nope.home.test +noall +authority)"       '^home\.test\.\s+3600\s+IN\s+SOA'
check "zone unknown type"   "$(d odd.home.test TYPE65280 +noall +answer)"  'TYPE65280 \\# 4 DEADBEEF'
check "TC without EDNS"     "$(d big.home.test TXT +noedns +ignore)"       'flags: qr aa tc'
check "TCP after TC"        "$(d big.home.test TXT +noedns)"               'ANSWER: 20'
check "EDNS 4096: TC above our 1232" "$(d big.home.test TXT +bufsize=4096 +ignore)" 'flags: qr aa tc'
check "EDNS fits in UDP"    "$(d info.home.test TXT +bufsize=1232 +ignore)" 'flags: qr aa rd ra;.*ANSWER: 1'
check "EDNS OPT answered"   "$(d www.home.test +bufsize=1232)"             'udp: 1232'
check "forward A"           "$(d www.up.test +noall +answer)"              '^www\.up\.test\.\s+100\s+IN\s+A\s+192\.0\.2\.1$'
check "forward CNAME"       "$(d name.up.test +noall +answer)"             '^name\.up\.test\.\s+[0-9]+\s+IN\s+CNAME\s+www\.up\.test\.$'
check "forward unknown"     "$(d blob.up.test TYPE65400 +noall +answer)"   'TYPE65400 \\# 3 010203'
check "forward NXDOMAIN"    "$(d none.up.test)"                            'status: NXDOMAIN'
check "forward over TCP"    "$(d www.up.test +tcp +noall +answer)"         '192\.0\.2\.1'
sleep 2.2
check "cache TTL lowered"   "$(d www.up.test +noall +answer)"              '^www\.up\.test\.\s+(9[0-8])\s+IN\s+A'
check "dnsq"                "$(./bin/dnsq -s 127.0.0.1:$P name.up.test)"   'www\.up\.test\.\s+[0-9]+\s+A\s+192\.0\.2\.1'
check "dnsq TC then TCP"    "$(./bin/dnsq -s 127.0.0.1:$P big.home.test TXT)" 'truncated.*TCP'
kill -0 "${pids[@]}" || { echo "FAIL a server stopped"; fail=1; }
exit $fail
