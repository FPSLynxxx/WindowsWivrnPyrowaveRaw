#include "net_transport.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace wivrn_win
{

namespace
{
constexpr uint32_t SHARD_MAGIC = 0x5756524Eu; // "WVRN"
constexpr size_t MAX_SHARD_PAYLOAD = 1360;
} // namespace

NetTransport::NetTransport()
{
	WSADATA wsa{};
	WSAStartup(MAKEWORD(2, 2), &wsa);
	shard_buf_.resize(sizeof(ShardHeader) + MAX_SHARD_PAYLOAD);
}

NetTransport::~NetTransport()
{
	stop();
	WSACleanup();
}

bool NetTransport::start(uint16_t port, bool tcp_only)
{
	stop();
	port_ = port;
	tcp_only_ = tcp_only;

	SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (ls == INVALID_SOCKET)
		return false;

	int yes = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = INADDR_ANY;
	addr.sin_port = htons(port_);
	if (bind(ls, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == SOCKET_ERROR)
	{
		closesocket(ls);
		return false;
	}
	if (listen(ls, 2) == SOCKET_ERROR)
	{
		closesocket(ls);
		return false;
	}

	SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (us != INVALID_SOCKET)
	{
		int sndbuf = 4 * 1024 * 1024;
		setsockopt(us, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));
	}

	listen_sock_ = static_cast<uintptr_t>(ls);
	udp_sock_ = static_cast<uintptr_t>(us);
	running_ = true;
	worker_ = std::thread(&NetTransport::accept_loop, this);
	return true;
}

void NetTransport::stop()
{
	running_ = false;
	connected_ = false;
	auto close_s = [](uintptr_t & s) {
		if (s != ~uintptr_t(0))
		{
			closesocket(static_cast<SOCKET>(s));
			s = ~uintptr_t(0);
		}
	};
	close_s(client_tcp_);
	close_s(listen_sock_);
	close_s(udp_sock_);
	if (worker_.joinable())
		worker_.join();
}

HeadsetPose NetTransport::latest_pose() const
{
	std::lock_guard<std::mutex> lock(pose_mtx_);
	return pose_;
}

void NetTransport::accept_loop()
{
	while (running_)
	{
		SOCKET ls = static_cast<SOCKET>(listen_sock_);
		if (ls == INVALID_SOCKET)
			break;

		sockaddr_in peer{};
		int plen = sizeof(peer);
		SOCKET cs = accept(ls, reinterpret_cast<sockaddr *>(&peer), &plen);
		if (cs == INVALID_SOCKET)
			break;

		int nodelay = 1;
		setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof(nodelay));
		int sndbuf = 4 * 1024 * 1024;
		setsockopt(cs, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));

		{
			std::lock_guard<std::mutex> lock(send_mtx_);
			if (client_tcp_ != ~uintptr_t(0))
				closesocket(static_cast<SOCKET>(client_tcp_));
			client_tcp_ = static_cast<uintptr_t>(cs);
			peer_ipv4_ = peer.sin_addr.s_addr;
			peer_udp_port_ = port_;
		}
		connected_ = true;

		// Read incoming HeadsetPose packets (sizeof(HeadsetPose) bytes) until disconnect
		HeadsetPose incoming{};
		while (running_)
		{
			int got = recv(cs, reinterpret_cast<char *>(&incoming), sizeof(incoming), MSG_WAITALL);
			if (got != static_cast<int>(sizeof(incoming)))
				break;
			std::lock_guard<std::mutex> lock(pose_mtx_);
			pose_ = incoming;
		}

		connected_ = false;
		{
			std::lock_guard<std::mutex> lock(send_mtx_);
			if (client_tcp_ == static_cast<uintptr_t>(cs))
			{
				closesocket(cs);
				client_tcp_ = ~uintptr_t(0);
			}
		}
	}
}

bool NetTransport::send_frame(uint8_t stream_idx, uint64_t frame_idx, std::span<const uint8_t> frame_bytes)
{
	if (!connected_.load() || frame_bytes.empty())
		return false;

	std::lock_guard<std::mutex> lock(send_mtx_);
	const size_t total = frame_bytes.size();
	const uint16_t shard_count = static_cast<uint16_t>((total + MAX_SHARD_PAYLOAD - 1) / MAX_SHARD_PAYLOAD);

	sockaddr_in dst{};
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = peer_ipv4_;
	dst.sin_port = htons(peer_udp_port_);

	SOCKET us = static_cast<SOCKET>(udp_sock_);
	SOCKET ts = static_cast<SOCKET>(client_tcp_);

	for (uint16_t idx = 0; idx < shard_count; ++idx)
	{
		const size_t off = size_t(idx) * MAX_SHARD_PAYLOAD;
		const uint16_t len = static_cast<uint16_t>(std::min(MAX_SHARD_PAYLOAD, total - off));

		ShardHeader hdr{};
		hdr.magic = SHARD_MAGIC;
		hdr.stream_idx = stream_idx;
		hdr.flags = (idx + 1 == shard_count) ? 1u : 0u;
		hdr.shard_idx = idx;
		hdr.shard_count = shard_count;
		hdr.payload_len = len;
		hdr.frame_idx = frame_idx;

		std::memcpy(shard_buf_.data(), &hdr, sizeof(hdr));
		std::memcpy(shard_buf_.data() + sizeof(hdr), frame_bytes.data() + off, len);
		const int pkt_len = static_cast<int>(sizeof(hdr) + len);

		if (tcp_only_ || us == INVALID_SOCKET)
		{
			if (ts == INVALID_SOCKET)
				return false;
			int sent_total = 0;
			while (sent_total < pkt_len)
			{
				int n = send(ts, reinterpret_cast<const char *>(shard_buf_.data()) + sent_total, pkt_len - sent_total, 0);
				if (n <= 0)
					return false;
				sent_total += n;
			}
		}
		else
		{
			if (sendto(us,
			           reinterpret_cast<const char *>(shard_buf_.data()),
			           pkt_len,
			           0,
			           reinterpret_cast<const sockaddr *>(&dst),
			           sizeof(dst)) == SOCKET_ERROR)
				return false;

			// Light micro-pace every 16 UDP packets (~4 us) to prevent Wi-Fi burst drops without throttling 90 Hz
			if (((idx + 1) & 15u) == 0u && idx + 1 < shard_count)
			{
				const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(4);
				while (std::chrono::steady_clock::now() < until)
					YieldProcessor();
			}
		}
	}
	return true;
}

} // namespace wivrn_win
