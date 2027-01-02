#include "net_transport.h"

#include "audio_capture.h"
#include "mdns_advertiser.h"
#include "wivrn_protocol.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>

namespace wivrn_win
{

namespace
{
constexpr uint32_t SHARD_MAGIC = 0x5756524Eu; // "WVRN"
constexpr size_t MAX_SHARD_PAYLOAD = 1360;

void net_log(const std::string & msg)
{
	char appdata[MAX_PATH]{};
	std::string dir = ".";
	if (GetEnvironmentVariableA("APPDATA", appdata, MAX_PATH) > 0)
		dir = std::string(appdata) + "\\WiVRnPyroWave";
	std::ofstream f(dir + "\\driver.log", std::ios::app);
	if (f.is_open())
		f << "[Net] " << msg << "\n";
}
} // namespace

NetTransport::NetTransport()
{
	WSADATA wsa{};
	WSAStartup(MAKEWORD(2, 2), &wsa);
	shard_buf_.resize(sizeof(ShardHeader) + MAX_SHARD_PAYLOAD);
	mdns_ = std::make_unique<MdnsAdvertiser>();
	wivrn_ = std::make_unique<WiVRnProtocolSession>();
	audio_cap_ = std::make_unique<WasapiLoopbackCapture>();
	mic_sink_ = std::make_unique<WasapiVirtualMicSink>();
}

NetTransport::~NetTransport()
{
	stop();
	mic_sink_.reset();
	audio_cap_.reset();
	wivrn_.reset();
	mdns_.reset();
	WSACleanup();
}

void NetTransport::set_stream_dims(uint32_t eye_width, uint32_t eye_height, float refresh_hz)
{
	eye_width_ = eye_width;
	eye_height_ = eye_height;
	refresh_hz_ = refresh_hz;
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
		setsockopt(us, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
		int buf_sz = 4 * 1024 * 1024;
		setsockopt(us, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&buf_sz), sizeof(buf_sz));
		setsockopt(us, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&buf_sz), sizeof(buf_sz));
		// Bind UDP socket to the same port so stock WiVRn clients can send handshake + tracking to UDP:9757
		sockaddr_in uaddr{};
		uaddr.sin_family = AF_INET;
		uaddr.sin_addr.s_addr = INADDR_ANY;
		uaddr.sin_port = htons(port_);
		if (bind(us, reinterpret_cast<sockaddr *>(&uaddr), sizeof(uaddr)) == SOCKET_ERROR)
		{
			net_log("Warning: UDP bind on port " + std::to_string(port_) + " failed (err=" + std::to_string(WSAGetLastError()) + ")");
		}
	}

	listen_sock_ = static_cast<uintptr_t>(ls);
	udp_sock_ = static_cast<uintptr_t>(us);
	running_ = true;

	const uint64_t proto_ver = WiVRnProtocolSession::protocol_version();
	char hexbuf[32]{};
	std::snprintf(hexbuf, sizeof(hexbuf), "%016llx", static_cast<unsigned long long>(proto_ver));
	const bool mdns_ok = mdns_ && mdns_->start(port_, proto_ver);
	net_log(std::string(tcp_only_ ? "Listening TCP-ONLY :" : "Listening TCP+UDP :") + std::to_string(port_) +
	        " | WiVRn protocol=" + hexbuf +
	        " | mDNS _wivrn._tcp=" + (mdns_ok ? "OK" : "FAILED"));

	worker_ = std::thread(&NetTransport::accept_loop, this);
	return true;
}

void NetTransport::stop()
{
	running_ = false;
	connected_ = false;
	is_wivrn_client_ = false;
	avp_has_gaze_ = false;
	if (mdns_)
		mdns_->stop();
	if (audio_cap_)
		audio_cap_->stop();
	if (mic_sink_)
		mic_sink_->stop();
	if (wivrn_)
		wivrn_->close();
	auto close_s = [](uintptr_t & s) {
		if (s != ~uintptr_t(0))
		{
			closesocket(static_cast<SOCKET>(s));
			s = ~uintptr_t(0);
		}
	};
	{
		std::lock_guard<std::mutex> lock(send_mtx_);
		close_s(client_tcp_);
	}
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

ControllerState NetTransport::latest_controller(int hand) const
{
	std::lock_guard<std::mutex> lock(pose_mtx_);
	return (hand == 0 || hand == 1) ? controllers_[hand] : ControllerState{};
}

WiVRnClientInfo NetTransport::wivrn_info() const
{
	std::lock_guard<std::mutex> lock(pose_mtx_);
	return wivrn_info_;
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

		// Auto-detect stock WiVRn client (Steam Frame / Linux / Android) vs Apple Vision Pro client
		if (wivrn_ && WiVRnProtocolSession::peek_is_wivrn_client(static_cast<uintptr_t>(cs)))
		{
			net_log("Client connected: stock WiVRn protocol detected, starting handshake...");
			WiVRnClientInfo info{};
			if (wivrn_->handshake(
			            static_cast<uintptr_t>(cs),
			            udp_sock_,
			            port_,
			            tcp_only_,
			            eye_width_,
			            eye_height_,
			            refresh_hz_,
			            info))
			{
				{
					std::lock_guard<std::mutex> lock(pose_mtx_);
					wivrn_info_ = info;
				}
				is_wivrn_client_ = true;
				connected_ = true;
				net_log("WiVRn handshake OK: system='" + info.system_name + "' eye=" +
				        std::to_string(info.eye_width) + "x" + std::to_string(info.eye_height) +
				        " gaze=" + (info.eye_gaze_supported ? "1" : "0") +
				        " speaker=" + (info.speaker_supported ? "1" : "0"));

				bool mic_started = false;
				if (info.mic_supported && mic_sink_)
				{
					mic_started = mic_sink_->start(48000, 1);
					if (mic_started)
						net_log("WASAPI Virtual Mic sink active (VB-Cable/VoiceMeeter detected)");
				}

				if (info.speaker_supported && audio_cap_)
				{
					uint32_t sr = 48000;
					uint8_t ch = 2;
					if (audio_cap_->start(
					            [this](std::span<const uint8_t> pcm) {
						            if (audio_enabled_.load() && wivrn_ && is_wivrn_client_.load())
							            wivrn_->send_audio(pcm);
					            },
					            sr,
					            ch))
					{
						wivrn_->send_audio_description(sr, ch, mic_started);
						net_log("WASAPI loopback audio started: " + std::to_string(sr) + " Hz, " + std::to_string(ch) + " ch");
					}
				}

				wivrn_->run_receive_loop(
				        running_,
				        [this](const HeadsetPose & p) {
					        std::lock_guard<std::mutex> lock(pose_mtx_);
					        pose_ = p;
				        },
				        [this](int hand, const ControllerState & c) {
					        if (hand == 0 || hand == 1)
					        {
						        std::lock_guard<std::mutex> lock(pose_mtx_);
						        controllers_[hand] = c;
					        }
				        },
				        [this](std::span<const uint8_t> mic_pcm) {
					        if (mic_enabled_.load() && mic_sink_ && mic_sink_->is_active())
						        mic_sink_->push_pcm(mic_pcm);
				        });
				if (audio_cap_)
					audio_cap_->stop();
				if (mic_sink_)
					mic_sink_->stop();
				net_log("WiVRn client disconnected");
			}
			else
			{
				net_log("WiVRn handshake FAILED");
			}
			connected_ = false;
			is_wivrn_client_ = false;
			wivrn_->close();
			{
				std::lock_guard<std::mutex> lock(pose_mtx_);
				controllers_[0].connected = false;
				controllers_[1].connected = false;
			}
		}
		else
		{
			net_log("Client connected: Apple Vision Pro direct mode");
			is_wivrn_client_ = false;
			avp_has_gaze_ = false;
			connected_ = true;

			// Read incoming HeadsetPose packets (sizeof(HeadsetPose) bytes) until disconnect
			HeadsetPose incoming{};
			while (running_)
			{
				int got = recv(cs, reinterpret_cast<char *>(&incoming), sizeof(incoming), MSG_WAITALL);
				if (got != static_cast<int>(sizeof(incoming)))
					break;
				// Vision Pro direct mode sends calibrated 2.0 m converged fovea UVs alongside eye_tangents
				if (incoming.eye_tangents[0][0] > 0.1f && incoming.eye_tangents[1][0] > 0.1f)
					avp_has_gaze_ = true;
				std::lock_guard<std::mutex> lock(pose_mtx_);
				pose_ = incoming;
			}
			connected_ = false;
			avp_has_gaze_ = false;
			net_log("Apple Vision Pro client disconnected");
		}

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

float NetTransport::rtt_ms() const
{
	return (is_wivrn_client_.load() && wivrn_) ? wivrn_->rtt_ms() : 0.0f;
}

float NetTransport::congestion_scale() const
{
	return (is_wivrn_client_.load() && wivrn_) ? wivrn_->congestion_scale() : 1.0f;
}

float NetTransport::live_refresh_hz() const
{
	return (is_wivrn_client_.load() && wivrn_) ? wivrn_->live_refresh_hz() : 0.0f;
}

bool NetTransport::user_present() const
{
	return (is_wivrn_client_.load() && wivrn_) ? wivrn_->user_present() : true;
}

bool NetTransport::has_eye_gaze() const
{
	if (is_wivrn_client_.load() && wivrn_)
		return wivrn_->has_eye_gaze();
	return avp_has_gaze_.load();
}

int64_t NetTransport::predict_display_time_ns() const
{
	return (is_wivrn_client_.load() && wivrn_) ? wivrn_->predict_display_time_ns() : 0;
}

BatteryState NetTransport::battery(int idx) const
{
	return (is_wivrn_client_.load() && wivrn_) ? wivrn_->battery(idx) : BatteryState{};
}

EyeLocalPose NetTransport::eye_local_pose(int eye) const
{
	return (is_wivrn_client_.load() && wivrn_) ? wivrn_->eye_local_pose(eye) : EyeLocalPose{};
}

void NetTransport::send_haptic(int hand, float duration_sec, float frequency_hz, float amplitude)
{
	if (connected_.load() && is_wivrn_client_.load() && wivrn_)
		wivrn_->send_haptic(hand, duration_sec, frequency_hz, amplitude);
}

std::string NetTransport::peer_ip_string() const
{
	if (!connected_.load())
		return {};
	in_addr a{};
	a.s_addr = peer_ipv4_;
	char buf[INET_ADDRSTRLEN]{};
	if (inet_ntop(AF_INET, &a, buf, sizeof(buf)))
		return std::string(buf);
	return {};
}

bool NetTransport::send_frame(
        uint8_t stream_idx,
        uint64_t frame_idx,
        std::span<const uint8_t> frame_bytes,
        const HeadsetPose & rendered_pose,
        int64_t display_time_ns)
{
	if (!connected_.load() || frame_bytes.empty())
		return false;

	if (is_wivrn_client_.load() && wivrn_)
		return wivrn_->send_video_frame(stream_idx, frame_idx, frame_bytes, rendered_pose, display_time_ns);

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

			// Clean micro-pace every 8 UDP packets (~12 us) to prevent Wi-Fi TX/RX burst drops
			if (((idx + 1) & 7u) == 0u && idx + 1 < shard_count)
			{
				const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(12);
				while (std::chrono::steady_clock::now() < until)
					YieldProcessor();
			}
		}
	}
	return true;
}

} // namespace wivrn_win
