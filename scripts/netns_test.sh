#!/usr/bin/env bash
# netns_test.sh - end-to-end test of tellink between two network namespaces.
#
#   sudo ./scripts/netns_test.sh [-n loops] [-c "chaos args"] [-l max_loss_%] [-s] [-k]
#     -n loops   repeat the whole test (default 1; PLAN.md M4 wants 10)
#     -c args    use chaos_relay with these options instead of socat
#                e.g. -c "-e 1e-3 -r 115200"   (1e-3 BER = ~1% byte errors)
#     -l pct     allowed ping loss in percent (default 0; raise it with -c)
#     -s         skip iperf3 (quick run)
#     -k         keep the module loaded at the end
#
# Each loop: attach, ping, iperf3 TCP+UDP, check counters, MTU change under
# load, rmmod-while-attached must fail, detach under load. Then the kernel
# log is scanned for BUG/WARNING/Oops.

set -euo pipefail
source "$(dirname "$0")/tellink_lib.sh"

LOOPS=1
MAX_LOSS=0
SKIP_IPERF=0
while getopts "n:c:l:skh" opt; do
	case $opt in
	n) LOOPS=$OPTARG ;;
	c) TL_CHAOS=$OPTARG ;;
	l) MAX_LOSS=$OPTARG ;;
	s) SKIP_IPERF=1 ;;
	k) TL_KEEP_MODULE=1 ;;
	*) sed -n '2,15p' "$0"; exit 2 ;;
	esac
done

FAILS=0
fail() { tl_log "FAIL: $*"; FAILS=$((FAILS + 1)); }
pass() { tl_log "ok:   $*"; }

tl_guard_host
tl_require
trap tl_cleanup EXIT

DMESG_START=$(tl_dmesg_mark)
tl_load_module

test_ping() {
	local out loss
	out=$(tl_nsA ping -c 20 -i 0.2 -W 2 "$TL_IP_B" || true)
	loss=$(sed -n 's/.* \([0-9.]*\)% packet loss.*/\1/p' <<<"$out")
	loss=${loss:-100}
	if awk -v l="$loss" -v m="$MAX_LOSS" 'BEGIN { exit !(l <= m) }'; then
		pass "ping loss ${loss}% (max ${MAX_LOSS}%)  $(tail -1 <<<"$out")"
	else
		fail "ping loss ${loss}% > ${MAX_LOSS}%"
	fi
}

test_iperf() {
	local out
	tl_nsB iperf3 -s -1 -D -B "$TL_IP_B" >/dev/null
	sleep 0.5
	if out=$(tl_nsA timeout 30 iperf3 -c "$TL_IP_B" -t 5 -f k 2>&1); then
		pass "iperf3 TCP: $(grep receiver <<<"$out" | awk '{print $(NF-2), $(NF-1)}')"
	else
		fail "iperf3 TCP: $out"
	fi

	tl_nsB iperf3 -s -1 -D -B "$TL_IP_B" >/dev/null
	sleep 0.5
	if out=$(tl_nsA timeout 30 iperf3 -c "$TL_IP_B" -u -b 100K -l 200 -t 5 -f k 2>&1); then
		pass "iperf3 UDP: $(grep receiver <<<"$out" | grep -o '[0-9/]* ([0-9.e+-]*%)')"
	else
		fail "iperf3 UDP: $out"
	fi
}

test_counters() {
	# Without chaos, every frame A sent must arrive at B (modulo in-flight).
	local txa rxb crcb
	txa=$(tl_stat "$TL_NS_A" "$TL_IFA" tx_packets)
	rxb=$(tl_stat "$TL_NS_B" "$TL_IFB" rx_packets)
	crcb=$(tl_stat "$TL_NS_B" "$TL_IFB" rx_crc_errors)
	if [ -z "$TL_CHAOS" ]; then
		if [ "$rxb" -le "$txa" ] && [ "$((txa - rxb))" -le 2 ] && [ "$crcb" -eq 0 ]; then
			pass "counters: A tx=$txa  B rx=$rxb  B crc_err=$crcb"
		else
			fail "counters mismatch: A tx=$txa  B rx=$rxb  B crc_err=$crcb"
		fi
	else
		pass "counters (chaos): A tx=$txa  B rx=$rxb  B crc_err=$crcb  B rx_errors=$(tl_stat "$TL_NS_B" "$TL_IFB" rx_errors)"
	fi
}

test_mtu_under_load() {
	tl_nsA ping -c 50 -i 0.02 -s 100 -W 1 "$TL_IP_B" >/dev/null 2>&1 &
	local pid=$!
	ip -n "$TL_NS_A" link set "$TL_IFA" mtu 128
	sleep 0.3
	ip -n "$TL_NS_A" link set "$TL_IFA" mtu 512 2>/dev/null ||
		ip -n "$TL_NS_A" link set "$TL_IFA" mtu 256
	sleep 0.3
	ip -n "$TL_NS_A" link set "$TL_IFA" mtu 256
	wait "$pid" || true
	if ip -n "$TL_NS_A" link set "$TL_IFA" mtu 100000 2>/dev/null; then
		fail "MTU above max_mtu was accepted"
	else
		pass "MTU change under load; MTU > max_mtu rejected"
	fi
}

test_rmmod_refused() {
	if rmmod tellink 2>/dev/null; then
		fail "rmmod succeeded while attached"
		tl_load_module
	else
		pass "rmmod refused while attached"
	fi
}

test_detach_under_load() {
	# Flood from A while B's tty is detached: B's interface must vanish
	# cleanly; A keeps sending into a dead pty without crashing.
	tl_nsA ping -f -c 2000 -W 1 "$TL_IP_B" >/dev/null 2>&1 &
	local pid=$!
	sleep 0.5
	tl_kill "$TL_ATTACH_B_PID"; TL_ATTACH_B_PID=""
	sleep 0.2
	tl_kill "$TL_ATTACH_A_PID"; TL_ATTACH_A_PID=""
	wait "$pid" 2>/dev/null || true
	if ip -n "$TL_NS_B" link show "$TL_IFB" >/dev/null 2>&1 ||
	   ip -n "$TL_NS_A" link show "$TL_IFA" >/dev/null 2>&1; then
		fail "interface still present after detach"
	else
		pass "detach under load: interfaces removed"
	fi
}

for i in $(seq "$LOOPS"); do
	tl_log "=== loop $i/$LOOPS ==="
	tl_link_up
	test_ping
	[ "$SKIP_IPERF" = 1 ] || test_iperf
	test_counters
	test_mtu_under_load
	test_rmmod_refused
	ip -n "$TL_NS_A" -s link show "$TL_IFA"
	test_detach_under_load
	tl_link_down
done

if tl_dmesg_check "$DMESG_START"; then
	pass "kernel log clean"
else
	fail "kernel log has BUG/WARNING/Oops (lines above)"
fi

if [ "${TL_KEEP_MODULE:-0}" != 1 ]; then
	if tl_unload_module; then pass "rmmod after detach"; else fail "rmmod after detach"; fi
fi

if [ "$FAILS" -eq 0 ]; then
	tl_log "PASSED ($LOOPS loop(s))"
else
	tl_log "FAILED: $FAILS check(s)"
	exit 1
fi
