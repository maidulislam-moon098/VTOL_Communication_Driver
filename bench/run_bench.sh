#!/usr/bin/env bash
# run_bench.sh - throughput / latency / loss over an emulated serial line.
#
#   sudo ./bench/run_bench.sh [-b "57600 115200 460800"] [-m "128 256 512"] [-t secs] [-e ber]
#
# For each (baud, MTU) pair, chaos_relay emulates the line speed (-r) and
# we measure:
#   rtt_ms      ping average RTT with 56-byte payload
#   tcp_kbps    iperf3 TCP goodput (receiver side)
#   theory_kbps max TCP goodput for this baud/MTU (see docs/PROTOCOL.md)
#   eff_pct     tcp_kbps / theory_kbps
#   udp_loss    iperf3 UDP loss at ~90% of the line rate
# Results: bench/results/bench-<timestamp>.csv
#
# On real hardware, use the same metrics by running ping/iperf3 by hand
# between the two hosts (see docs/RESULTS.md).

set -euo pipefail
source "$(dirname "$0")/../scripts/tellink_lib.sh"

BAUDS="57600 115200 460800"
MTUS="128 256 512"
DUR=10
BER=0
while getopts "b:m:t:e:h" opt; do
	case $opt in
	b) BAUDS=$OPTARG ;;
	m) MTUS=$OPTARG ;;
	t) DUR=$OPTARG ;;
	e) BER=$OPTARG ;;
	*) sed -n '2,16p' "$0"; exit 2 ;;
	esac
done

# Theoretical TCP goodput in kbit/s:
#   line carries baud/10 bytes/s (8N1); one frame = MTU + 6 bytes overhead
#   (2 END + hdr + seq + 2 CRC) + ~MTU*2/256 escapes for random data;
#   TCP payload per frame = MTU - 40 (IPv4 + TCP headers, no options;
#   Linux adds 12 bytes of timestamps, so we subtract 52).
theory_kbps() {
	awk -v b="$1" -v m="$2" 'BEGIN {
		wire = m + 6 + m * 2 / 256
		printf "%.1f", (b / 10) * (m - 52) / wire * 8 / 1000
	}'
}

TL_MOD_PARAMS="max_mtu=1500"
tl_guard_host
TL_CHAOS="-r 9600"	# so tl_require checks for chaos_relay
tl_require
trap tl_cleanup EXIT
tl_load_module

mkdir -p "$TL_ROOT/bench/results"
CSV=$TL_ROOT/bench/results/bench-$(date +%Y%m%d-%H%M%S).csv
echo "baud,mtu,ber,rtt_ms,tcp_kbps,theory_kbps,eff_pct,udp_loss_pct" >"$CSV"

for baud in $BAUDS; do
	for mtu in $MTUS; do
		TL_BAUD=$baud
		TL_CHAOS="-r $baud"
		[ "$BER" != 0 ] && TL_CHAOS="$TL_CHAOS -e $BER"
		tl_link_up
		ip -n "$TL_NS_A" link set "$TL_IFA" mtu "$mtu"
		ip -n "$TL_NS_B" link set "$TL_IFB" mtu "$mtu"

		rtt=$(tl_nsA ping -c 20 -i 0.3 -W 3 "$TL_IP_B" |
		      awk -F/ '/^rtt|^round-trip/ { print $5 }')

		tl_nsB iperf3 -s -1 -D -B "$TL_IP_B" >/dev/null; sleep 0.5
		tcp=$(tl_nsA timeout $((DUR + 20)) iperf3 -c "$TL_IP_B" -t "$DUR" -f k -M $((mtu - 40)) |
		      awk '/receiver/ { for (i = 1; i <= NF; i++) if ($i == "Kbits/sec") print $(i-1) }')

		theory=$(theory_kbps "$baud" "$mtu")
		eff=$(awk -v t="${tcp:-0}" -v m="$theory" 'BEGIN { printf "%.1f", m > 0 ? 100 * t / m : 0 }')

		udp_rate=$(awk -v b="$baud" 'BEGIN { printf "%dK", b * 0.9 / 1000 }')
		tl_nsB iperf3 -s -1 -D -B "$TL_IP_B" >/dev/null; sleep 0.5
		loss=$(tl_nsA timeout $((DUR + 20)) iperf3 -c "$TL_IP_B" -u -b "$udp_rate" \
			-l $((mtu - 28)) -t "$DUR" -f k |
		       grep receiver | grep -o '([0-9.e+-]*%)' | tr -d '()%')

		echo "$baud,$mtu,$BER,${rtt:-NA},${tcp:-NA},$theory,$eff,${loss:-NA}" | tee -a "$CSV"
		tl_link_down
	done
done

tl_log "results: $CSV"
column -s, -t "$CSV" 2>/dev/null || cat "$CSV"
