// SPDX-License-Identifier: GPL-2.0
// ground_station - live MAVLink telemetry and link quality over tel0.
//
//   ground_station [--port 14550] [--iface tel0] [--csv log.csv]
//
// Shows, per vehicle (sysid):
//   - latest ATTITUDE (deg) and heartbeat age
//   - message rate (msgs/s over the last second)
//   - loss from MAVLink sequence numbers (8-bit per-sender counter)
//   - round-trip latency from TIMESYNC (we send ts1, vehicle echoes it)
// and, with --iface, the tellink driver counters from
// /sys/class/net/<iface>/statistics so app-level loss can be compared with
// link-level drops (CRC / frame errors).

#include <algorithm>
#include <csignal>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <string>

#include "common.hpp"

namespace {

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

constexpr uint8_t kGcsSysId = 255;
constexpr uint8_t kGcsCompId = MAV_COMP_ID_MISSIONPLANNER;

struct Vehicle {
	sockaddr_in addr{};
	bool have_seq = false;
	uint8_t last_seq = 0;
	uint64_t received = 0;
	uint64_t lost = 0;
	uint64_t heartbeats = 0;
	uint64_t last_hb_us = 0;
	uint64_t msgs_this_sec = 0;
	double rate = 0;
	mavlink_attitude_t att{};
	bool have_att = false;
	// RTT stats from TIMESYNC (milliseconds)
	double rtt_last = NAN, rtt_min = INFINITY, rtt_max = 0, rtt_sum = 0;
	uint64_t rtt_count = 0;
};

uint64_t read_counter(const std::string &iface, const char *name)
{
	std::ifstream f("/sys/class/net/" + iface + "/statistics/" + name);
	uint64_t v = 0;
	f >> v;
	return v;
}

double deg(float rad) { return rad * 180.0 / M_PI; }

void handle(Vehicle &v, const mavlink_message_t &msg, uint64_t now_ns)
{
	// Loss from the sender's 8-bit sequence. Gap of k means k messages missing.
	if (v.have_seq)
		v.lost += static_cast<uint8_t>(msg.seq - v.last_seq - 1);
	v.last_seq = msg.seq;
	v.have_seq = true;
	v.received++;
	v.msgs_this_sec++;

	switch (msg.msgid) {
	case MAVLINK_MSG_ID_HEARTBEAT:
		v.heartbeats++;
		v.last_hb_us = now_ns / 1000;
		break;
	case MAVLINK_MSG_ID_ATTITUDE:
		mavlink_msg_attitude_decode(&msg, &v.att);
		v.have_att = true;
		break;
	case MAVLINK_MSG_ID_TIMESYNC: {
		mavlink_timesync_t ts;
		mavlink_msg_timesync_decode(&msg, &ts);
		if (ts.tc1 == 0 || ts.ts1 <= 0)
			break;	// a request from someone else, ignore
		double rtt = static_cast<double>(now_ns - static_cast<uint64_t>(ts.ts1)) / 1e6;
		v.rtt_last = rtt;
		v.rtt_min = std::min(v.rtt_min, rtt);
		v.rtt_max = std::max(v.rtt_max, rtt);
		v.rtt_sum += rtt;
		v.rtt_count++;
		break;
	}
	default:
		break;
	}
}

void draw(const std::map<uint8_t, Vehicle> &vehicles, const std::string &iface,
	  uint64_t start_us)
{
	const uint64_t now = tl::now_us();
	std::printf("\033[H\033[2J");	// home + clear
	std::printf("TelLink ground station   uptime %.0f s\n\n",
		    static_cast<double>(now - start_us) / 1e6);

	if (vehicles.empty())
		std::printf("waiting for MAVLink on UDP...\n");

	for (const auto &[sysid, v] : vehicles) {
		const double total = static_cast<double>(v.received + v.lost);
		const double loss = total > 0 ? 100.0 * static_cast<double>(v.lost) / total : 0;
		std::printf("vehicle %u  @ %s\n", sysid, tl::to_string(v.addr).c_str());
		std::printf("  heartbeat   %llu  (last %.1f s ago)\n",
			    (unsigned long long)v.heartbeats,
			    v.last_hb_us ? static_cast<double>(now - v.last_hb_us) / 1e6 : -1.0);
		if (v.have_att)
			std::printf("  attitude    roll %7.2f  pitch %7.2f  yaw %7.2f deg  (t=%u ms)\n",
				    deg(v.att.roll), deg(v.att.pitch), deg(v.att.yaw),
				    v.att.time_boot_ms);
		std::printf("  rate        %.1f msg/s\n", v.rate);
		std::printf("  messages    rx %llu  lost %llu  loss %.2f %%\n",
			    (unsigned long long)v.received, (unsigned long long)v.lost, loss);
		if (v.rtt_count)
			std::printf("  RTT         last %.1f  min %.1f  avg %.1f  max %.1f ms  (%llu samples)\n",
				    v.rtt_last, v.rtt_min, v.rtt_sum / static_cast<double>(v.rtt_count),
				    v.rtt_max, (unsigned long long)v.rtt_count);
		std::printf("\n");
	}

	if (!iface.empty()) {
		std::printf("driver %s:  rx_packets %llu  rx_errors %llu (crc %llu, frame %llu, length %llu)  rx_dropped %llu\n",
			    iface.c_str(),
			    (unsigned long long)read_counter(iface, "rx_packets"),
			    (unsigned long long)read_counter(iface, "rx_errors"),
			    (unsigned long long)read_counter(iface, "rx_crc_errors"),
			    (unsigned long long)read_counter(iface, "rx_frame_errors"),
			    (unsigned long long)read_counter(iface, "rx_length_errors"),
			    (unsigned long long)read_counter(iface, "rx_dropped"));
		std::printf("             tx_packets %llu  tx_errors %llu  tx_dropped %llu\n",
			    (unsigned long long)read_counter(iface, "tx_packets"),
			    (unsigned long long)read_counter(iface, "tx_errors"),
			    (unsigned long long)read_counter(iface, "tx_dropped"));
	}
	std::fflush(stdout);
}

} // namespace

int main(int argc, char **argv)
{
	if (tl::arg_flag(argc, argv, "-h") || tl::arg_flag(argc, argv, "--help")) {
		std::cout << "usage: ground_station [--port n] [--iface tel0] [--csv file]\n";
		return 0;
	}
	const auto port = static_cast<uint16_t>(std::stoi(tl::arg_value(argc, argv, "--port", "14550")));
	const std::string iface = tl::arg_value(argc, argv, "--iface", "");
	const std::string csv_path = tl::arg_value(argc, argv, "--csv", "");

	std::signal(SIGINT, on_signal);
	std::signal(SIGTERM, on_signal);

	tl::UdpSocket sock(port);
	std::ofstream csv;
	if (!csv_path.empty()) {
		csv.open(csv_path);
		csv << "t_s,sysid,rate,received,lost,rtt_ms,drv_rx_packets,drv_rx_errors\n";
	}

	std::map<uint8_t, Vehicle> vehicles;
	mavlink_status_t status{};
	uint8_t buf[2048];
	const uint64_t start = tl::now_us();
	uint64_t next_tick = start + 1'000'000;

	while (!g_stop) {
		uint64_t now = tl::now_us();
		int timeout_ms = next_tick > now ? static_cast<int>((next_tick - now + 999) / 1000) : 0;

		sockaddr_in from{};
		if (auto n = sock.recv(buf, sizeof(buf), from, timeout_ms)) {
			const uint64_t rx_ns = tl::now_ns();
			mavlink_message_t msg;
			for (size_t i = 0; i < *n; i++) {
				if (!mavlink_parse_char(MAVLINK_COMM_0, buf[i], &msg, &status))
					continue;
				Vehicle &v = vehicles[msg.sysid];
				v.addr = from;
				handle(v, msg, rx_ns);
			}
		}

		now = tl::now_us();
		if (now < next_tick)
			continue;
		next_tick += 1'000'000;

		// Once per second: rates, TIMESYNC probes, redraw, CSV.
		for (auto &[sysid, v] : vehicles) {
			v.rate = static_cast<double>(v.msgs_this_sec);
			v.msgs_this_sec = 0;

			mavlink_timesync_t req{};
			req.tc1 = 0;
			req.ts1 = static_cast<int64_t>(tl::now_ns());
			mavlink_message_t out;
			mavlink_msg_timesync_encode(kGcsSysId, kGcsCompId, &out, &req);
			sock.send_msg(out, v.addr);

			if (csv.is_open())
				csv << static_cast<double>(now - start) / 1e6 << ',' << int(sysid) << ','
				    << v.rate << ',' << v.received << ',' << v.lost << ','
				    << v.rtt_last << ','
				    << (iface.empty() ? 0 : read_counter(iface, "rx_packets")) << ','
				    << (iface.empty() ? 0 : read_counter(iface, "rx_errors")) << '\n';
		}
		draw(vehicles, iface, start);
	}
	return 0;
}
