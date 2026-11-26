// SPDX-License-Identifier: GPL-2.0
// Shared helpers for vehicle_sim and ground_station: clocks, UDP socket, args.
#pragma once

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>

#include <common/mavlink.h>

namespace tl {

inline uint64_t now_ns()
{
	using namespace std::chrono;
	return static_cast<uint64_t>(
		duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

inline uint64_t now_us() { return now_ns() / 1000; }

// Parse "a.b.c.d:port".
inline sockaddr_in parse_endpoint(const std::string &s)
{
	auto colon = s.rfind(':');
	if (colon == std::string::npos)
		throw std::invalid_argument("expected ip:port, got " + s);
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_port = htons(static_cast<uint16_t>(std::stoi(s.substr(colon + 1))));
	if (inet_pton(AF_INET, s.substr(0, colon).c_str(), &a.sin_addr) != 1)
		throw std::invalid_argument("bad IPv4 address in " + s);
	return a;
}

inline std::string to_string(const sockaddr_in &a)
{
	char ip[INET_ADDRSTRLEN];
	inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip));
	return std::string(ip) + ":" + std::to_string(ntohs(a.sin_port));
}

// Small RAII UDP socket. One MAVLink message per datagram.
class UdpSocket {
public:
	explicit UdpSocket(uint16_t bind_port = 0)
	{
		fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
		if (fd_ < 0)
			throw std::runtime_error(std::string("socket: ") + std::strerror(errno));
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_ANY);
		a.sin_port = htons(bind_port);
		if (::bind(fd_, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0)
			throw std::runtime_error(std::string("bind: ") + std::strerror(errno));
	}
	~UdpSocket() { if (fd_ >= 0) ::close(fd_); }
	UdpSocket(const UdpSocket &) = delete;
	UdpSocket &operator=(const UdpSocket &) = delete;

	bool send_msg(const mavlink_message_t &msg, const sockaddr_in &to)
	{
		uint8_t buf[MAVLINK_MAX_PACKET_LEN];
		uint16_t len = mavlink_msg_to_send_buffer(buf, &msg);
		ssize_t n = ::sendto(fd_, buf, len, 0,
				     reinterpret_cast<const sockaddr *>(&to), sizeof(to));
		return n == len;
	}

	// Wait up to timeout_ms for a datagram. Returns its size, or nullopt on timeout.
	std::optional<size_t> recv(uint8_t *buf, size_t cap, sockaddr_in &from, int timeout_ms)
	{
		pollfd p{fd_, POLLIN, 0};
		int r = ::poll(&p, 1, timeout_ms);
		if (r <= 0)
			return std::nullopt;
		socklen_t fl = sizeof(from);
		ssize_t n = ::recvfrom(fd_, buf, cap, 0, reinterpret_cast<sockaddr *>(&from), &fl);
		if (n < 0)
			return std::nullopt;
		return static_cast<size_t>(n);
	}

private:
	int fd_ = -1;
};

// Tiny "--key value" argument reader.
inline std::string arg_value(int argc, char **argv, const std::string &key, const std::string &def)
{
	for (int i = 1; i + 1 < argc; i++)
		if (key == argv[i])
			return argv[i + 1];
	return def;
}

inline bool arg_flag(int argc, char **argv, const std::string &key)
{
	for (int i = 1; i < argc; i++)
		if (key == argv[i])
			return true;
	return false;
}

} // namespace tl
