#!/bin/sh
# SPDX-License-Identifier: MIT
#
# IPv6 conformance and robustness against the stack on a Linux TAP device (docs/ipv6.md). In the
# rto5s-fuzz container, rto5s at /src:
#
#   docker run --rm --cap-add NET_ADMIN --device /dev/net/tun -v <rto5s>:/src -w /src rto5s-fuzz \
#       emulation/conformance/ipv6/run_tap.sh [core|robust|all] [net_tap|net_tap_conformance]
#
# Builds apps/net_tap with AddressSanitizer (preset linux-asan), makes the TAP device rto5s0 (the
# container's side is the test link), starts the target and runs
#   core    the scapy suite emulation/conformance/ipv6/core.py (with --slow)
#   robust  ipv6toolkit and THC-IPv6 floods and fragment attacks; after each the target must
#           still answer an echo request, and ASan must have found nothing
# The target's output (and an ASan report, if any) is in build/linux-asan/net_tap.log.
# Exit code: the number of failed checks.
set -u
what=${1:-all}
target=${2:-net_tap}
tap=rto5s0
mac=02:00:00:00:00:02
log=build/linux-asan/net_tap.log

cmake --preset linux-asan >/dev/null
cmake --build --preset linux-asan --target "$target" >/dev/null || exit 100

ip tuntap add "$tap" mode tap 2>/dev/null
ip link set "$tap" up
# The container's own stack stays quiet on the test link: no DAD, RS or MLD of its own.
sysctl -qw "net.ipv6.conf.$tap.accept_ra=0" "net.ipv6.conf.$tap.autoconf=0" 2>/dev/null
export ASAN_OPTIONS=abort_on_error=1:detect_leaks=0
rm -f "$log"
"build/linux-asan/apps/net_tap/$target" "$tap" >"$log" 2>&1 &
pid=$!
trap 'kill $pid 2>/dev/null' EXIT
i=0
until grep -q "^ipv6: fe80.* added" "$log"; do
    i=$((i + 1))
    if [ "$i" -gt 100 ] || ! kill -0 $pid 2>/dev/null; then
        echo "net_tap did not come up:"; cat "$log"; exit 100
    fi
    sleep 0.1
done
nut=$(sed -n 's/^ipv6: \(fe80[^ ]*\) added/\1/p' "$log" | head -n 1)
echo "target $target at $nut ($mac)"

failed=0
alive() {  # $1: what ran before
    if ! kill -0 $pid 2>/dev/null; then
        echo "[FAIL] $1: net_tap ended"; tail -n 40 "$log"; failed=$((failed + 1)); return
    fi
    # (scapy, not the container's ping: its kernel takes no part in the test link). The target
    # must recover: three tries, about 30 s, for queues and neighbor entries of the flood to drain.
    for try in 1 2 3; do
        if python3 emulation/conformance/ipv6/core.py --iface "$tap" --mac "$mac" --ping; then
            echo "[PASS] $1: the target still answers$( [ "$try" -gt 1 ] && echo " (after $try tries)")"
            return
        fi
        sleep 5
    done
    echo "[FAIL] $1: the target no longer answers"; failed=$((failed + 1))
}

if [ "$what" = core ] || [ "$what" = all ]; then
    python3 emulation/conformance/ipv6/core.py --iface "$tap" --mac "$mac" --tcp-port 7 --each --slow
    failed=$((failed + $?))
fi

if [ "$what" = robust ] || [ "$what" = all ]; then
    # Each attack runs for its time limit (status 124) or to its end; its output is in
    # build/linux-asan/robust/<name>.log. An attack that fails to start counts as failed: a
    # tool that sent nothing proves nothing.
    mkdir -p build/linux-asan/robust
    attack() {  # $1: name, $2: seconds, the rest: the command
        name=$1 seconds=$2
        shift 2
        timeout "$seconds" "$@" >"build/linux-asan/robust/$name.log" 2>&1
        status=$?
        if [ "$status" -ne 0 ] && [ "$status" -ne 124 ]; then
            echo "[FAIL] $name: the attack did not run (status $status):"; head -n 5 "build/linux-asan/robust/$name.log"
            failed=$((failed + 1))
        fi
        alive "$name"
    }
    # ipv6toolkit (SI6): neighbor cache, router, fragment and TCP resource exhaustion
    # (-F: random sources per round, -l -z 1: a round every second)
    attack ns6-flood 20 ns6 -i "$tap" -d "$nut" -t "$nut" -F 2000 -l -z 1
    attack na6-flood 20 na6 -i "$tap" -d ff02::1 -t "$nut" -o -F 2000 -l -z 1
    attack ra6-flood 20 ra6 -i "$tap" -d ff02::1 -P 2001:db8::/64#LA -F 2000 -l -z 1
    attack frag6-flood 20 frag6 -i "$tap" -d "$nut" --flood-frags 2000 -l -z 1
    attack frag6-policy 60 frag6 -i "$tap" -d "$nut" --frag-reass-policy
    attack tcp6-syn-flood 20 tcp6 -i "$tap" -d "$nut" -a 7 -X S -F 2000 -l -z 1
    attack icmp6-ptb-flood 20 icmp6 -i "$tap" -d "$nut" -t 2 -l -z 1
    # THC-IPv6 (Debian: atk6-*): rogue routers, neighbor, MLD and redirect floods, header fuzzing
    for a in flood_router26 flood_router6 flood_advertise6 flood_solicitate6 flood_mld26 flood_redir6; do
        attack "$a" 20 "atk6-$a" "$tap"
    done
    # (ndpexhaust26 needs a global address on the attacker's side and floods a /64 the target
    # routes to: ns6 -F above already fills the neighbor cache from 2000 sources)
    attack flood_unreach6 20 atk6-flood_unreach6 -R "$tap" "$nut"
    attack toobig6 20 atk6-toobig6 "$tap" "$nut" fe80::1 1280
    attack fuzz_ip6 60 atk6-fuzz_ip6 -x "$tap" "$nut"
    attack implementation6 120 atk6-implementation6 "$tap" "$nut"
    # Its FAILED means "no echo reply", which is right for most cases (bad lengths, checksums,
    # unknown headers, routing type 0). These must be answered; the others are listed in the log.
    for t in "normal ping6" "hop-by-hop ignore option	" "destination ignore option	" "2 destination headers" \
             "one-shot fragmentation" "source-routing (done)" "fragmentation source-route (done)" \
             "fragmentation destination source-route" "hop-by-hop fragmentation source-route" \
             "destination fragmentation source-route" "direct neighbor solicitation	" "filled ignore" \
             "filled padding" "ping with hop count 0"; do
        line=$(grep -F "$t" build/linux-asan/robust/implementation6.log | head -n 1)
        case $line in
            *PASSED*) echo "[PASS] implementation6: $t" ;;
            *) echo "[FAIL] implementation6: $line"; failed=$((failed + 1)) ;;
        esac
    done
    # ... and these must be refused with a Parameter Problem: Hop-by-Hop behind a Fragment header
    # (RFC 8200 4.3), routing type 0 with segments left (RFC 5095), AH/ESP (no IPsec)
    for t in "fragmentation hop-by-hop source-route" "source-routing (todo)" "zero AH" "zero ESP"; do
        line=$(grep -F "$t" build/linux-asan/robust/implementation6.log | head -n 1)
        case $line in
            *"error reply [4:"*) echo "[PASS] implementation6: $t refused" ;;
            *) echo "[FAIL] implementation6: $line"; failed=$((failed + 1)) ;;
        esac
    done
    # A DAD denial attacker answers every DAD probe: the target keeps its link-local address and
    # gives up only on the global one it would make (RFC 4862 5.4.5) - it must not crash or loop.
    timeout 20 atk6-dos-new-ip6 "$tap" >build/linux-asan/robust/dos-new-ip6.log 2>&1 &
    attacker=$!
    sleep 1
    python3 - "$tap" <<'PY' >/dev/null 2>&1
import sys
from scapy.all import Ether, IPv6, ICMPv6ND_RA, ICMPv6NDOptPrefixInfo, ICMPv6NDOptSrcLLAddr, sendp
sendp(Ether(src="02:00:00:00:01:fe", dst="33:33:00:00:00:01") / IPv6(src="fe80::200:ff:fe00:1fe", dst="ff02::1", hlim=255)
      / ICMPv6ND_RA(routerlifetime=1800) / ICMPv6NDOptSrcLLAddr(lladdr="02:00:00:00:01:fe")
      / ICMPv6NDOptPrefixInfo(prefix="2001:db8:dad::", prefixlen=64, L=1, A=1), iface=sys.argv[1], verbose=False)
PY
    wait $attacker
    alive "dos-new-ip6: DAD denial"
fi

if grep -q "AddressSanitizer\|runtime error" "$log"; then
    echo "[FAIL] sanitizer report in $log"; failed=$((failed + 1))
fi
echo "$failed failed"
exit "$failed"
