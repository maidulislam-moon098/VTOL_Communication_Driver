# shellcheck shell=bash
# tellink_lib.sh - shared setup for netns_test.sh and bench/ scripts. Source it.
#
# Topology built by tl_link_up:
#
#   netns tlA                                                      netns tlB
#   10.77.0.1 [telX] <- ldisc <- ptyA | relay (socat/chaos) | ptyB -> ldisc -> [telY] 10.77.0.2
#
# Variables you may set before calling:
#   TL_BAUD        baud passed to tellinkattach (pty ignores it; chaos -r emulates it)
#   TL_CHAOS       chaos_relay options (e.g. "-e 1e-4 -r 57600"); empty = socat
#   TL_MOD_PARAMS  insmod parameters (e.g. "mtu=256 max_mtu=1500")
#   TL_ALLOW_HOST  set to 1 to skip the "VM or Pi only" guard

TL_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
TL_KO=$TL_ROOT/kernel/tellink.ko
TL_ATTACH=$TL_ROOT/tools/tellinkattach
TL_CHAOS_BIN=$TL_ROOT/tools/chaos_relay
TL_NS_A=tlA
TL_NS_B=tlB
TL_IP_A=10.77.0.1
TL_IP_B=10.77.0.2
TL_BAUD=${TL_BAUD:-115200}
TL_CHAOS=${TL_CHAOS:-}
TL_MOD_PARAMS=${TL_MOD_PARAMS:-}

TL_WORK=""
TL_RELAY_PID=""
TL_ATTACH_A_PID=""
TL_ATTACH_B_PID=""
TL_IFA=""
TL_IFB=""
TL_LOADED_MODULE=0

tl_log()  { printf '[tellink] %s\n' "$*"; }
tl_die()  { printf '[tellink] ERROR: %s\n' "$*" >&2; exit 1; }

# CLAUDE.md safety rule: never load the module on the owner's main machine.
tl_guard_host() {
	[ "${TL_ALLOW_HOST:-0}" = 1 ] && return 0
	if command -v systemd-detect-virt >/dev/null 2>&1 &&
	   systemd-detect-virt -q; then
		return 0
	fi
	if grep -qi 'raspberry pi' /proc/device-tree/model 2>/dev/null; then
		return 0
	fi
	tl_die "not a VM or Raspberry Pi; refusing to load a kernel module (set TL_ALLOW_HOST=1 to override)"
}

tl_require() {
	[ "$(id -u)" -eq 0 ] || tl_die "run as root"
	[ -f "$TL_KO" ] || tl_die "missing $TL_KO (make -C kernel)"
	[ -x "$TL_ATTACH" ] || tl_die "missing $TL_ATTACH (make -C tools)"
	local c
	for c in ip ping iperf3; do
		command -v "$c" >/dev/null || tl_die "missing command: $c"
	done
	if [ -n "$TL_CHAOS" ]; then
		[ -x "$TL_CHAOS_BIN" ] || tl_die "missing $TL_CHAOS_BIN (make -C tools)"
	else
		command -v socat >/dev/null || tl_die "missing command: socat"
	fi
}

tl_load_module() {
	if ! lsmod | grep -q '^tellink '; then
		# shellcheck disable=SC2086
		insmod "$TL_KO" $TL_MOD_PARAMS || tl_die "insmod failed"
		TL_LOADED_MODULE=1
		tl_log "loaded tellink.ko $TL_MOD_PARAMS"
	fi
}

tl_unload_module() {
	if [ "$TL_LOADED_MODULE" = 1 ] && lsmod | grep -q '^tellink '; then
		rmmod tellink || return 1
		tl_log "unloaded tellink.ko"
	fi
	TL_LOADED_MODULE=0
	return 0
}

# Wait until a file exists and is non-empty (max ~5 s).
tl_wait_file() {
	local f=$1 i
	for i in $(seq 50); do
		[ -s "$f" ] && return 0
		sleep 0.1
	done
	return 1
}

tl_start_relay() {
	if [ -n "$TL_CHAOS" ]; then
		# shellcheck disable=SC2086
		"$TL_CHAOS_BIN" -A "$TL_WORK/ptyA" -B "$TL_WORK/ptyB" $TL_CHAOS \
			2>"$TL_WORK/relay.log" &
	else
		socat -d -d \
			"pty,raw,echo=0,link=$TL_WORK/ptyA" \
			"pty,raw,echo=0,link=$TL_WORK/ptyB" \
			2>"$TL_WORK/relay.log" &
	fi
	TL_RELAY_PID=$!
	local i
	for i in $(seq 50); do
		[ -e "$TL_WORK/ptyA" ] && [ -e "$TL_WORK/ptyB" ] && return 0
		sleep 0.1
	done
	tl_die "relay did not create ptys (see $TL_WORK/relay.log)"
}

# Attach both ends, move each interface into its namespace, configure IPs.
tl_link_up() {
	TL_WORK=$(mktemp -d /tmp/tellink.XXXXXX)
	tl_start_relay

	"$TL_ATTACH" -q -s "$TL_BAUD" "$TL_WORK/ptyA" >"$TL_WORK/ifA" &
	TL_ATTACH_A_PID=$!
	"$TL_ATTACH" -q -s "$TL_BAUD" "$TL_WORK/ptyB" >"$TL_WORK/ifB" &
	TL_ATTACH_B_PID=$!
	tl_wait_file "$TL_WORK/ifA" || tl_die "attach A failed"
	tl_wait_file "$TL_WORK/ifB" || tl_die "attach B failed"
	TL_IFA=$(cat "$TL_WORK/ifA")
	TL_IFB=$(cat "$TL_WORK/ifB")

	ip netns add "$TL_NS_A"
	ip netns add "$TL_NS_B"
	ip link set "$TL_IFA" netns "$TL_NS_A"
	ip link set "$TL_IFB" netns "$TL_NS_B"
	ip -n "$TL_NS_A" link set lo up
	ip -n "$TL_NS_B" link set lo up
	ip -n "$TL_NS_A" addr add "$TL_IP_A" peer "$TL_IP_B/32" dev "$TL_IFA"
	ip -n "$TL_NS_B" addr add "$TL_IP_B" peer "$TL_IP_A/32" dev "$TL_IFB"
	ip -n "$TL_NS_A" link set "$TL_IFA" up
	ip -n "$TL_NS_B" link set "$TL_IFB" up
	tl_log "link up: $TL_NS_A/$TL_IFA ($TL_IP_A) <-> $TL_NS_B/$TL_IFB ($TL_IP_B)${TL_CHAOS:+ chaos: $TL_CHAOS}"
}

tl_kill() {
	local pid=$1
	[ -n "$pid" ] || return 0
	kill "$pid" 2>/dev/null || true
	wait "$pid" 2>/dev/null || true
}

tl_link_down() {
	tl_kill "$TL_ATTACH_A_PID"; TL_ATTACH_A_PID=""
	tl_kill "$TL_ATTACH_B_PID"; TL_ATTACH_B_PID=""
	tl_kill "$TL_RELAY_PID";    TL_RELAY_PID=""
	ip netns del "$TL_NS_A" 2>/dev/null || true
	ip netns del "$TL_NS_B" 2>/dev/null || true
	[ -n "$TL_WORK" ] && rm -rf "$TL_WORK"
	TL_WORK=""
}

tl_cleanup() {
	tl_link_down
	[ "${TL_KEEP_MODULE:-0}" = 1 ] || tl_unload_module
}

tl_nsA() { ip netns exec "$TL_NS_A" "$@"; }
tl_nsB() { ip netns exec "$TL_NS_B" "$@"; }

# Read one counter: tl_stat <ns> <ifname> <name>, e.g. tl_stat tlA tel0 tx_packets
tl_stat() {
	ip netns exec "$1" cat "/sys/class/net/$2/statistics/$3"
}

# Count of kernel log lines, to scan only new lines later.
tl_dmesg_mark() { dmesg | wc -l; }

tl_dmesg_check() {
	local since=$1
	if dmesg | tail -n +"$((since + 1))" |
	   grep -E 'BUG:|Oops|WARNING:|general protection|KASAN|kmemleak|refcount_t' ; then
		return 1
	fi
	return 0
}
