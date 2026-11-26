// SPDX-License-Identifier: GPL-2.0
// vehicle_sim - the "drone" side: publishes MAVLink over UDP on tel0.
//
//   vehicle_sim [--gs 10.77.0.1:14550] [--rate 10] [--sysid 1] [--port 14555]
//
// Sends HEARTBEAT at 1 Hz and ATTITUDE at --rate Hz (fake, smooth motion),
// and answers TIMESYNC requests so the ground station can measure RTT.
// Budget: one ATTITUDE datagram is ~40 B MAVLink + 28 B IP/UDP + 6 B
// TelLink = ~74 B on the wire; at 57600 baud (5760 B/s) that allows ~70 Hz.

#include <algorithm>
#include <csignal>
#include <cmath>
#include <cstdio>
#include <iostream>

#include "common.hpp"

namespace {

volatile std::sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

constexpr uint8_t kCompId = MAV_COMP_ID_AUTOPILOT1;

mavlink_message_t make_heartbeat(uint8_t sysid)
{
	mavlink_heartbeat_t hb{};
	hb.type = MAV_TYPE_VTOL_TILTROTOR;
	hb.autopilot = MAV_AUTOPILOT_GENERIC;
	hb.base_mode = MAV_MODE_FLAG_CUSTOM_MODE_ENABLED;
	hb.custom_mode = 0;
	hb.system_status = MAV_STATE_ACTIVE;
	mavlink_message_t msg;
	mavlink_msg_heartbeat_encode(sysid, kCompId, &msg, &hb);
	return msg;
}

// Fake but plausible attitude: slow roll/pitch oscillation and a yaw turn.
mavlink_message_t make_attitude(uint8_t sysid, uint32_t time_boot_ms)
{
	const float t = static_cast<float>(time_boot_ms) / 1000.0f;
	mavlink_attitude_t att{};
	att.time_boot_ms = time_boot_ms;
	att.roll = 0.20f * std::sin(0.5f * t);
	att.pitch = 0.10f * std::sin(0.3f * t + 1.0f);
	att.yaw = std::fmod(0.1f * t, 2.0f * static_cast<float>(M_PI)) - static_cast<float>(M_PI);
	att.rollspeed = 0.10f * std::cos(0.5f * t);
	att.pitchspeed = 0.03f * std::cos(0.3f * t + 1.0f);
	att.yawspeed = 0.1f;
	mavlink_message_t msg;
	mavlink_msg_attitude_encode(sysid, kCompId, &msg, &att);
	return msg;
}

} // namespace

int main(int argc, char **argv)
{
	if (tl::arg_flag(argc, argv, "-h") || tl::arg_flag(argc, argv, "--help")) {
		std::cout << "usage: vehicle_sim [--gs ip:port] [--rate hz] [--sysid n] [--port n]\n";
		return 0;
	}
	const auto gs = tl::parse_endpoint(tl::arg_value(argc, argv, "--gs", "10.77.0.1:14550"));
	const double rate = std::stod(tl::arg_value(argc, argv, "--rate", "10"));
	const auto sysid = static_cast<uint8_t>(std::stoi(tl::arg_value(argc, argv, "--sysid", "1")));
	const auto port = static_cast<uint16_t>(std::stoi(tl::arg_value(argc, argv, "--port", "14555")));

	std::signal(SIGINT, on_signal);
	std::signal(SIGTERM, on_signal);

	tl::UdpSocket sock(port);
	std::cout << "vehicle_sim: sysid " << int(sysid) << " -> " << tl::to_string(gs)
		  << ", ATTITUDE " << rate << " Hz" << std::endl;

	const uint64_t t0 = tl::now_us();
	const uint64_t att_period = static_cast<uint64_t>(1e6 / rate);
	uint64_t next_hb = t0, next_att = t0, next_report = t0 + 5'000'000;
	uint64_t sent = 0, send_fail = 0, timesync_replies = 0;

	mavlink_status_t status{};
	uint8_t buf[2048];

	while (!g_stop) {
		uint64_t now = tl::now_us();

		if (now >= next_hb) {
			if (sock.send_msg(make_heartbeat(sysid), gs))
				sent++;
			else
				send_fail++;
			next_hb += 1'000'000;
		}
		if (now >= next_att) {
			auto ms = static_cast<uint32_t>((now - t0) / 1000);
			if (sock.send_msg(make_attitude(sysid, ms), gs))
				sent++;
			else
				send_fail++;
			next_att += att_period;
			if (next_att < now)	// fell behind (e.g. TX queue full): don't burst
				next_att = now + att_period;
		}
		if (now >= next_report) {
			std::printf("vehicle_sim: sent=%llu send_fail=%llu timesync_replies=%llu\n",
				    (unsigned long long)sent, (unsigned long long)send_fail,
				    (unsigned long long)timesync_replies);
			std::fflush(stdout);
			next_report += 5'000'000;
		}

		// Sleep until the next deadline, but wake up for incoming TIMESYNC.
		uint64_t next = std::min(next_hb, next_att);
		now = tl::now_us();
		int timeout_ms = next > now ? static_cast<int>((next - now + 999) / 1000) : 0;

		sockaddr_in from{};
		auto n = sock.recv(buf, sizeof(buf), from, timeout_ms);
		if (!n)
			continue;

		mavlink_message_t msg;
		for (size_t i = 0; i < *n; i++) {
			if (!mavlink_parse_char(MAVLINK_COMM_0, buf[i], &msg, &status))
				continue;
			if (msg.msgid != MAVLINK_MSG_ID_TIMESYNC)
				continue;
			mavlink_timesync_t ts;
			mavlink_msg_timesync_decode(&msg, &ts);
			if (ts.tc1 != 0)
				continue;	// a response, not a request
			// Reply: tc1 = our clock, ts1 = their timestamp echoed back.
			mavlink_timesync_t reply{};
			reply.tc1 = static_cast<int64_t>(tl::now_ns());
			reply.ts1 = ts.ts1;
			mavlink_message_t out;
			mavlink_msg_timesync_encode(sysid, kCompId, &out, &reply);
			if (sock.send_msg(out, from))
				timesync_replies++;
		}
	}
	std::cout << "vehicle_sim: stopped, sent " << sent << std::endl;
	return 0;
}
