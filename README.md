# TelLink

**IP networking over a serial telemetry radio, done in the Linux kernel.**

TelLink is a Linux kernel driver that turns a serial link (a UART, a USB-UART adapter, or a
SiK-style drone telemetry radio) into a normal point-to-point network interface called `tel0`.
Once it is attached, ordinary IP tools work over the radio: `ping`, `iperf3`, `ssh` and MAVLink
over UDP.

```
 Vehicle (Raspberry Pi)                                     Ground station (laptop / Pi)
┌───────────────────────┐                                  ┌───────────────────────┐
│ MAVLink app (UDP)     │                                  │ ground_station (UDP)  │
│ IP stack              │                                  │ IP stack              │
│ tel0  ◄── tellink.ko  │      57600 baud telemetry        │ tellink.ko ──► tel0   │
│ UART / USB-UART       │ ◄──────── radio link ──────────► │ UART / USB-UART       │
└───────────────────────┘                                  └───────────────────────┘
```

---

## Why this project exists

### The problem

Drones and other remote vehicles usually talk to the ground through a cheap serial telemetry radio:
a box that looks like a UART on both ends and moves a few kilobytes per second. Everything that
crosses it has to be squeezed through a raw byte pipe. In practice this means:

- **Every application invents its own framing.** Each one decides on its own where a message starts,
  how corruption is detected and what happens after a lost byte.
- **Standard tools don't work.** There is no way to `ping` the vehicle, measure the link with
  `iperf3`, or `ssh` in to read a log, because the link isn't a network.
- **Only one program can own the serial port.** Sharing the link between a MAVLink autopilot stream,
  a debug console and a custom payload needs a hand-written multiplexer.
- **Link quality is invisible.** When telemetry stutters, there are no counters saying whether bytes
  were corrupted, dropped or delayed.

### The idea

Solve framing once, at the right layer and let the rest of the system see a normal network
interface. This is the same approach SLIP and PPP took for modems decades ago. TelLink applies it
to modern telemetry radios and adds what a noisy RF link needs:

- **A CRC-16 on every frame.** Corrupted packets are dropped and counted, not delivered.
- **Fast resynchronization after garbage or a lost byte.** The decoder runs byte by byte inside
  the kernel.
- **Sequence numbers.** Lost frames on the radio show up as a counter.
- **Real interface statistics.** `ip -s link show tel0` reports CRC, frame and length errors.

Once `tel0` exists, the Linux IP stack does the rest: routing, UDP and TCP multiplexing and
sockets for any number of programs. MAVLink ground stations, `ping`, `iperf3` and `ssh` all work
unchanged.

### Why in the kernel

A user-space bridge using TUN would also work. We chose a **kernel line discipline + `net_device`**
because this project is mainly about learning and demonstrating Linux kernel driver engineering:

- the tty layer and line disciplines (how bytes travel from a UART interrupt into a driver)
- `net_device`, `sk_buff`, TX flow control (`netif_stop_queue` / `netif_wake_queue`) and stats
- execution contexts (hardirq, softirq, process), locking (`spin_lock_bh`, RCU) and teardown
  ordering
- testing kernel code without real hardware: network namespaces, pty pairs and fault injection
- measuring and profiling with ftrace and perf

It also builds on our background in drone telemetry protocols and ground-station software. The
end-to-end goal is a MAVLink ground station receiving live telemetry over `tel0`, with link-quality
numbers that match the driver's own counters.

---

## How it works

```
RX: UART irq ─► tty flip buffer ─► tl_receive_buf (line discipline)
        ─► tl_frame decoder (unstuff + CRC) ─► sk_buff ─► netif_rx ─► IP stack

TX: IP stack ─► tl_xmit (net_device) ─► tl_encode ─► tty->ops->write ─► UART
        tty full? stop queue ... tty has room ─► write_wakeup ─► tl_tx_work ─► wake queue
```

**Wire format** (full spec in [docs/PROTOCOL.md](docs/PROTOCOL.md)):

```
END | stuffed( ver/type:1 | seq:1 | IP packet:N | CRC-16:2 ) | END        END = 0xC0
```

- SLIP-style byte stuffing (RFC 1055), so frames can be decoded one byte at a time
- CRC-16/CCITT over the header and payload
- Default MTU 256, adjustable up to `max_mtu` (module parameter)

## Features

- Line discipline on `N_DEVELOPMENT` and a `tel%d` point-to-point interface (raw IP, no ARP)
- Framing codec shared between the kernel and user-space tests: pure C, no allocation
- TX flow control with deferred work for slow lines and a TX watchdog for stalled links
- 64-bit stats that are safe on 32-bit CPUs (`u64_stats_sync`), plus decoder detail in debugfs
- Safe teardown on detach, tty hangup (USB unplug) and `rmmod` (refused while attached)
- `chaos_relay`: a virtual serial cable with bit errors, drops, garbage, delay and baud emulation
- End-to-end tests in two network namespaces, no hardware needed
- A C++17 MAVLink vehicle simulator and ground station that show loss, rate, RTT and driver counters

## Repository layout

| Path | What |
|---|---|
| `common/tl_frame.[ch]` | Encoder, CRC-16, incremental decoder. Shared by the kernel and the tests. |
| `kernel/tellink_main.c` | Line discipline + net_device (`tellink.ko`) |
| `tools/tellinkattach.c` | Sets raw mode and baud, attaches the line discipline, prints the interface name |
| `tools/chaos_relay.c` | A pty pair that injects bit flips, drops, garbage, delay and a baud limit |
| `tests/test_frame.c` | Unit and randomized tests for the codec (ASan + UBSan) |
| `scripts/netns_test.sh` | End-to-end test: two network namespaces linked over a pty pair |
| `bench/` | Throughput and latency sweep, ftrace/perf profiling |
| `groundstation/` | C++17 MAVLink vehicle simulator and ground station |
| `warmup/` | Learning modules: hello world and a ring-buffer char device |
| `docs/` | Protocol spec, plan, results, learning log |

## Getting started

Requirements: Linux 6.6+ with headers, `build-essential`, `socat`, `iperf3`, `iproute2`; optionally
`trace-cmd`, `perf` and `cmake`.

```bash
sudo apt install build-essential linux-headers-$(uname -r) socat iperf3 trace-cmd linux-perf cmake git

make -C tests check        # codec unit tests (run on any OS)
make -C kernel             # builds tellink.ko
make -C tools              # tellinkattach, chaos_relay
```

### Running without hardware

```bash
sudo ./scripts/netns_test.sh -n 10                           # clean pty link, 10 loops
sudo ./scripts/netns_test.sh -c "-e 1e-3 -r 115200" -l 20    # noisy 115200-baud link
sudo ./bench/run_bench.sh                                    # results in bench/results/
```

### On real hardware

Two boards are wired TX to RX, RX to TX and GND to GND, or connected through a pair of telemetry
radios. Then on each side:

```bash
sudo insmod kernel/tellink.ko
sudo ./tools/tellinkattach -s 57600 /dev/ttyAMA0 &       # prints tel0
sudo ip addr add 10.77.0.1 peer 10.77.0.2/32 dev tel0    # .1/.2 swapped on the other side
sudo ip link set tel0 up
ping 10.77.0.2
```

### Inspecting the link

```bash
ip -s link show tel0                        # packets, bytes, CRC / frame / length errors
sudo ls /sys/kernel/debug/tellink/*/        # runts, bad escapes, sequence gaps, ...
```

### Ground station

```bash
git clone --depth 1 https://github.com/mavlink/c_library_v2 groundstation/third_party/c_library_v2
cmake -S groundstation -B groundstation/build && cmake --build groundstation/build

./groundstation/build/ground_station --iface tel0              # ground side
./groundstation/build/vehicle_sim --gs 10.77.0.1:14550         # vehicle side
```

## License

GPL-2.0 (required for Linux kernel modules). See the `SPDX-License-Identifier` header in each source file.
