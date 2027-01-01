#include "vrcft_bridge.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace wivrn_win
{

VrcftOscBridge::~VrcftOscBridge()
{
	stop();
}

bool VrcftOscBridge::start(uint16_t relay_port, uint16_t vrcft_port)
{
	stop();
	relay_port_ = relay_port;
	vrcft_port_ = vrcft_port;

	SOCKET tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (tx == INVALID_SOCKET)
		return false;
	tx_sock_ = static_cast<uintptr_t>(tx);

	SOCKET rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (rx != INVALID_SOCKET)
	{
		int yes = 1;
		setsockopt(rx, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = INADDR_ANY;
		addr.sin_port = htons(relay_port_);
		if (bind(rx, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == SOCKET_ERROR)
		{
			closesocket(rx);
			rx = INVALID_SOCKET;
		}
	}
	rx_sock_ = (rx != INVALID_SOCKET) ? static_cast<uintptr_t>(rx) : ~uintptr_t(0);

	running_ = true;
	if (rx_sock_ != ~uintptr_t(0))
		thread_ = std::thread(&VrcftOscBridge::relay_loop, this);
	return true;
}

void VrcftOscBridge::stop()
{
	running_ = false;
	if (rx_sock_ != ~uintptr_t(0))
	{
		closesocket(static_cast<SOCKET>(rx_sock_));
		rx_sock_ = ~uintptr_t(0);
	}
	if (thread_.joinable())
		thread_.join();
	{
		std::lock_guard<std::mutex> lk(tx_mtx_);
		if (tx_sock_ != ~uintptr_t(0))
		{
			closesocket(static_cast<SOCKET>(tx_sock_));
			tx_sock_ = ~uintptr_t(0);
		}
	}
}

void VrcftOscBridge::relay_loop()
{
	SOCKET rx = static_cast<SOCKET>(rx_sock_);
	sockaddr_in dst{};
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	dst.sin_port = htons(vrcft_port_);

	std::vector<char> buf(4096);
	while (running_)
	{
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(rx, &rfds);
		timeval tv{0, 200'000};
		int r = select(0, &rfds, nullptr, nullptr, &tv);
		if (r <= 0 || !FD_ISSET(rx, &rfds))
			continue;

		sockaddr_in src{};
		int slen = sizeof(src);
		int n = recvfrom(rx, buf.data(), static_cast<int>(buf.size()), 0, reinterpret_cast<sockaddr *>(&src), &slen);
		if (n > 0 && enabled_.load() && tx_sock_ != ~uintptr_t(0))
		{
			last_relay_ms_.store(GetTickCount64());
			std::lock_guard<std::mutex> lk(tx_mtx_);
			sendto(static_cast<SOCKET>(tx_sock_), buf.data(), n, 0, reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
		}
	}
}

void VrcftOscBridge::send_osc_float(const char * address, float value)
{
	if (!enabled_.load() || tx_sock_ == ~uintptr_t(0))
		return;

	// Build standard OSC 1.0 message: null-terminated padded address + ",f\0\0" + big-endian IEEE754 float
	const size_t addr_len = std::strlen(address) + 1;
	const size_t addr_pad = (addr_len + 3) & ~size_t(3);
	uint8_t pkt[64]{};
	if (addr_pad + 8 > sizeof(pkt))
		return;

	std::memcpy(pkt, address, addr_len);
	pkt[addr_pad + 0] = ',';
	pkt[addr_pad + 1] = 'f';
	pkt[addr_pad + 2] = 0;
	pkt[addr_pad + 3] = 0;

	uint32_t bits = 0;
	std::memcpy(&bits, &value, sizeof(bits));
	pkt[addr_pad + 4] = static_cast<uint8_t>((bits >> 24) & 0xFF);
	pkt[addr_pad + 5] = static_cast<uint8_t>((bits >> 16) & 0xFF);
	pkt[addr_pad + 6] = static_cast<uint8_t>((bits >> 8) & 0xFF);
	pkt[addr_pad + 7] = static_cast<uint8_t>(bits & 0xFF);

	sockaddr_in dst{};
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	dst.sin_port = htons(vrcft_port_);

	std::lock_guard<std::mutex> lk(tx_mtx_);
	sendto(static_cast<SOCKET>(tx_sock_),
	       reinterpret_cast<const char *>(pkt),
	       static_cast<int>(addr_pad + 8),
	       0,
	       reinterpret_cast<const sockaddr *>(&dst),
	       sizeof(dst));
}

void VrcftOscBridge::emit_eye_gaze(float left_u, float left_v, float right_u, float right_v)
{
	if (!enabled_.load())
		return;
	// If Babble-Frame-Runtime is actively relaying richer eye+mouth OSC packets (< 1.5s ago),
	// let Babble own the VRCFT eye channels instead of overwriting them with simple OpenXR gaze.
	const uint64_t now_ms = GetTickCount64();
	const uint64_t last = last_relay_ms_.load();
	if (last > 0 && now_ms - last < 1500)
		return;

	const float lx = std::clamp((left_u - 0.5f) * 2.0f, -1.0f, 1.0f);
	const float ly = std::clamp((0.5f - left_v) * 2.0f, -1.0f, 1.0f);
	const float rx = std::clamp((right_u - 0.5f) * 2.0f, -1.0f, 1.0f);
	const float ry = std::clamp((0.5f - right_v) * 2.0f, -1.0f, 1.0f);

	send_osc_float("/LeftEyeX", lx);
	send_osc_float("/LeftEyeY", ly);
	send_osc_float("/RightEyeX", rx);
	send_osc_float("/RightEyeY", ry);
}

} // namespace wivrn_win
