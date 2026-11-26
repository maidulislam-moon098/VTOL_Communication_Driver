#!/usr/bin/env bash
# profile.sh - see where time goes in the driver during an iperf3 run.
#
#   sudo ./bench/profile.sh [ftrace|perf] [-r baud]
#
#   ftrace: trace-cmd function_graph limited to the tellink entry points,
#           shows per-call duration of tl_xmit / tl_receive_buf / tl_tx_work.
#   perf:   system-wide perf record with call graphs; look for tl_crc16,
#           tl_decode_byte, pty_write and lock contention.
# Output goes to bench/results/.

set -euo pipefail
source "$(dirname "$0")/../scripts/tellink_lib.sh"

MODE=${1:-ftrace}
shift || true
BAUD=0
while getopts "r:" opt; do
	case $opt in
	r) BAUD=$OPTARG ;;
	*) exit 2 ;;
	esac
done

tl_guard_host
TL_CHAOS="-r $BAUD"	# 0 = unlimited, still uses chaos_relay
tl_require
trap tl_cleanup EXIT
tl_load_module
tl_link_up

OUT=$TL_ROOT/bench/results
mkdir -p "$OUT"
STAMP=$(date +%Y%m%d-%H%M%S)

tl_nsB iperf3 -s -1 -D -B "$TL_IP_B" >/dev/null
sleep 0.5

case $MODE in
ftrace)
	command -v trace-cmd >/dev/null || tl_die "install trace-cmd"
	trace-cmd record -p function_graph \
		-g tl_xmit -g tl_receive_buf -g tl_tx_work -g tl_write_wakeup \
		-o "$OUT/trace-$STAMP.dat" \
		ip netns exec "$TL_NS_A" iperf3 -c "$TL_IP_B" -t 5 >/dev/null
	trace-cmd report -i "$OUT/trace-$STAMP.dat" >"$OUT/trace-$STAMP.txt"
	tl_log "trace: $OUT/trace-$STAMP.txt"
	# Average duration per top-level call (function_graph prints "| } /* name */" with time)
	grep -E '[0-9.]+ us .*\} /\* tl_(xmit|receive_buf|tx_work) \*/' "$OUT/trace-$STAMP.txt" |
		awk '{ for (i = 1; i <= NF; i++) if ($i == "us") { t = $(i-1) }
		       n = $NF == "*/" ? $(NF-1) : $NF; sum[n] += t; cnt[n]++ }
		     END { for (k in sum) printf "%-20s calls=%d avg=%.2f us\n", k, cnt[k], sum[k]/cnt[k] }' || true
	;;
perf)
	command -v perf >/dev/null || tl_die "install linux-perf"
	perf record -a -g -o "$OUT/perf-$STAMP.data" -- \
		ip netns exec "$TL_NS_A" iperf3 -c "$TL_IP_B" -t 5 >/dev/null
	perf report -i "$OUT/perf-$STAMP.data" --stdio --no-children \
		--sort symbol 2>/dev/null | head -60 | tee "$OUT/perf-$STAMP.txt"
	;;
*)
	tl_die "mode must be ftrace or perf"
	;;
esac
