#include "wivrn_protocol.h"

#ifdef _MSC_VER
#ifndef __builtin_unreachable
#define __builtin_unreachable() __assume(0)
#endif
#endif

#include <openxr/openxr.h>
#ifndef XR_FACE_PARAMETER_COUNT_ANDROID
#define XR_FACE_PARAMETER_COUNT_ANDROID 68
#define XR_FACE_REGION_CONFIDENCE_COUNT_ANDROID 3
typedef enum XrFaceTrackingStateANDROID
{
	XR_FACE_TRACKING_STATE_PAUSED_ANDROID = 0,
	XR_FACE_TRACKING_STATE_STOPPED_ANDROID = 1,
	XR_FACE_TRACKING_STATE_TRACKING_ANDROID = 2,
	XR_FACE_TRACKING_STATE_MAX_ENUM_ANDROID = 0x7FFFFFFF
} XrFaceTrackingStateANDROID;
#endif
#ifndef XR_FULL_BODY_JOINT_COUNT_META
#define XR_FULL_BODY_JOINT_COUNT_META 84
#endif
#ifndef XR_BODY_JOINT_COUNT_BD
#define XR_BODY_JOINT_COUNT_BD 24
#endif

#include "wivrn_packets.h"
#include "wivrn_serialization.h"

namespace wivrn
{
template <>
struct serialization_traits<std::byte, void>
{
	static constexpr void type_hash(details::hash_context & h)
	{
		h.feed("enum");
		h.feed(sizeof(std::byte) * 8);
		h.feed("{");
		h.feed("}");
	}
	static void serialize(std::byte value, serialization_packet & packet)
	{
		packet.write(&value, sizeof(value));
	}
	static std::byte deserialize(deserialization_packet & packet)
	{
		std::byte value{};
		packet.read(reinterpret_cast<char *>(&value), sizeof(value));
		return value;
	}
	static bool consteval is_trivially_serializable() { return true; }
	static size_t size(const std::byte &) { return sizeof(std::byte); }
};
} // namespace wivrn

#include "protocol_version.h"

// Minimal no-op stubs for crypto::bignum (only referenced by pin_check variants in
// wivrn::packets; never invoked during LAN encryption_disabled sessions).
namespace crypto
{
void deleter::operator()(BIGNUM *) {}
bignum::bignum(int64_t) {}
bignum bignum::from_hex(const char *) { return bignum{}; }
bignum bignum::from_data(const std::string &) { return bignum{}; }
std::string bignum::to_data() const { return {}; }
bignum operator-(const bignum &, const bignum &) { return bignum{}; }
} // namespace crypto

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace wivrn_win
{

namespace
{

template <typename T>
std::vector<uint8_t> serialize_to_headset(const T & pkt)
{
	wivrn::to_headset::packets variant_pkt = pkt;
	wivrn::serialization_packet sp;
	sp.serialize(variant_pkt);
	// Flatten all spans in serialization_packet into contiguous bytes
	std::vector<std::span<uint8_t>> & spans = sp;
	size_t total = 0;
	for (auto & s: spans)
		total += s.size();
	std::vector<uint8_t> out;
	out.reserve(total);
	for (auto & s: spans)
		out.insert(out.end(), s.begin(), s.end());
	return out;
}

bool deserialize_from_headset(const std::vector<uint8_t> & bytes, wivrn::from_headset::packets & out)
{
	if (bytes.empty())
		return false;
	try
	{
		auto holder = std::shared_ptr<uint8_t[]>(new uint8_t[bytes.size()]);
		std::memcpy(holder.get(), bytes.data(), bytes.size());
		wivrn::deserialization_packet dp{holder, std::span<uint8_t>(holder.get(), bytes.size())};
		out = dp.deserialize<wivrn::from_headset::packets>();
		return true;
	}
	catch (...)
	{
		return false;
	}
}

int64_t steady_now_ns()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
	               std::chrono::steady_clock::now().time_since_epoch())
	        .count();
}

} // namespace

WiVRnProtocolSession::~WiVRnProtocolSession()
{
	close();
}

uint64_t WiVRnProtocolSession::protocol_version()
{
	return wivrn::protocol_version;
}

bool WiVRnProtocolSession::peek_is_wivrn_client(uintptr_t tcp_sock)
{
	SOCKET s = static_cast<SOCKET>(tcp_sock);
	if (s == INVALID_SOCKET)
		return false;

	// Wait up to 400 ms for the first 13 bytes: [u32 len][u8 variant=0][u64 protocol_version]
	fd_set rfds;
	FD_ZERO(&rfds);
	FD_SET(s, &rfds);
	timeval tv{0, 400'000};
	if (select(0, &rfds, nullptr, nullptr, &tv) <= 0)
		return false;

	uint8_t peek[13]{};
	int n = recv(s, reinterpret_cast<char *>(peek), sizeof(peek), MSG_PEEK);
	if (n < 13)
		return false;

	uint32_t pkt_len = 0;
	std::memcpy(&pkt_len, peek, 4);
	uint8_t variant_idx = peek[4];
	uint64_t peer_proto = 0;
	std::memcpy(&peer_proto, peek + 5, 8);

	return (pkt_len >= 9 && pkt_len < 65536 && variant_idx == 0 && peer_proto == wivrn::protocol_version);
}

bool WiVRnProtocolSession::send_tcp_packet(const std::vector<uint8_t> & serialized)
{
	SOCKET s = static_cast<SOCKET>(tcp_sock_);
	if (s == INVALID_SOCKET || serialized.empty())
		return false;

	uint32_t len = static_cast<uint32_t>(serialized.size());
	std::vector<uint8_t> framed(sizeof(len) + serialized.size());
	std::memcpy(framed.data(), &len, sizeof(len));
	std::memcpy(framed.data() + sizeof(len), serialized.data(), serialized.size());

	size_t sent = 0;
	while (sent < framed.size())
	{
		int n = send(s, reinterpret_cast<const char *>(framed.data() + sent), static_cast<int>(framed.size() - sent), 0);
		if (n <= 0)
			return false;
		sent += static_cast<size_t>(n);
	}
	return true;
}

bool WiVRnProtocolSession::send_udp_packet(const std::vector<uint8_t> & serialized)
{
	SOCKET us = static_cast<SOCKET>(udp_sock_);
	if (!has_udp_peer_ || us == INVALID_SOCKET)
		return send_tcp_packet(serialized);

	sockaddr_in dst{};
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = peer_ipv4_;
	dst.sin_port = htons(peer_udp_port_);
	int n = sendto(us, reinterpret_cast<const char *>(serialized.data()), static_cast<int>(serialized.size()), 0,
	               reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
	return n == static_cast<int>(serialized.size());
}

bool WiVRnProtocolSession::recv_tcp_packet(std::vector<uint8_t> & out_payload, int timeout_ms)
{
	SOCKET s = static_cast<SOCKET>(tcp_sock_);
	if (s == INVALID_SOCKET)
		return false;

	if (timeout_ms >= 0)
	{
		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(s, &rfds);
		timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
		int r = select(0, &rfds, nullptr, nullptr, &tv);
		if (r <= 0)
			return false;
	}

	auto recv_all = [&](uint8_t * dst, size_t count) -> bool {
		size_t got = 0;
		while (got < count)
		{
			int n = recv(s, reinterpret_cast<char *>(dst + got), static_cast<int>(count - got), 0);
			if (n <= 0)
				return false;
			got += static_cast<size_t>(n);
		}
		return true;
	};

	uint32_t payload_size = 0;
	if (!recv_all(reinterpret_cast<uint8_t *>(&payload_size), sizeof(payload_size)))
		return false;
	if (payload_size == 0 || payload_size > 16 * 1024 * 1024)
		return false;

	out_payload.resize(payload_size);
	return recv_all(out_payload.data(), payload_size);
}

bool WiVRnProtocolSession::handshake(
        uintptr_t tcp_sock,
        uintptr_t udp_sock,
        uint16_t stream_port,
        bool tcp_only,
        uint32_t eye_width,
        uint32_t eye_height,
        float refresh_hz,
        WiVRnClientInfo & out_info)
{
	tcp_sock_ = tcp_sock;
	udp_sock_ = udp_sock;
	eye_width_ = eye_width;
	eye_height_ = eye_height;
	has_udp_peer_ = false;
	active_ = false;
	has_eye_gaze_.store(false);

	sockaddr_in peer{};
	int plen = sizeof(peer);
	if (getpeername(static_cast<SOCKET>(tcp_sock_), reinterpret_cast<sockaddr *>(&peer), &plen) == 0)
		peer_ipv4_ = peer.sin_addr.s_addr;

	std::vector<uint8_t> raw;
	wivrn::from_headset::packets pkt;

	// 1. Receive client crypto_handshake
	if (!recv_tcp_packet(raw, 5000) || !deserialize_from_headset(raw, pkt))
		return false;
	if (!std::holds_alternative<wivrn::from_headset::crypto_handshake>(pkt))
		return false;
	const auto & ch = std::get<wivrn::from_headset::crypto_handshake>(pkt);
	if (ch.protocol_version != wivrn::protocol_version)
	{
		wivrn::to_headset::crypto_handshake rej{};
		rej.state = wivrn::to_headset::crypto_handshake::crypto_state::incompatible_version;
		send_tcp_packet(serialize_to_headset(rej));
		return false;
	}

	// 2. Reply encryption_disabled (zero-friction LAN connect from stock WiVRn client)
	{
		wivrn::to_headset::crypto_handshake rep{};
		rep.state = wivrn::to_headset::crypto_handshake::crypto_state::encryption_disabled;
		if (!send_tcp_packet(serialize_to_headset(rep)))
			return false;
	}

	// 3. Receive client confirmation crypto_handshake
	if (!recv_tcp_packet(raw, 5000) || !deserialize_from_headset(raw, pkt))
		return false;
	if (!std::holds_alternative<wivrn::from_headset::crypto_handshake>(pkt))
		return false;

	// 4. Send server handshake with UDP stream_port (or -1 for TCP-only)
	const int advertised_port = (tcp_only || static_cast<SOCKET>(udp_sock_) == INVALID_SOCKET) ? -1 : int(stream_port);
	{
		wivrn::to_headset::handshake hs{};
		hs.stream_port = advertised_port;
		if (!send_tcp_packet(serialize_to_headset(hs)))
			return false;
	}

	// 5. Wait for client from_headset::handshake on UDP (preferred) or TCP
	bool got_stream_hs = false;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	std::vector<uint8_t> udp_rx(4096);
	while (!got_stream_hs && std::chrono::steady_clock::now() < deadline)
	{
		fd_set rfds;
		FD_ZERO(&rfds);
		SOCKET ts = static_cast<SOCKET>(tcp_sock_);
		SOCKET us = static_cast<SOCKET>(udp_sock_);
		FD_SET(ts, &rfds);
		if (advertised_port >= 0 && us != INVALID_SOCKET)
			FD_SET(us, &rfds);

		timeval tv{0, 100'000};
		if (select(0, &rfds, nullptr, nullptr, &tv) <= 0)
			continue;

		if (advertised_port >= 0 && us != INVALID_SOCKET && FD_ISSET(us, &rfds))
		{
			sockaddr_in from{};
			int flen = sizeof(from);
			int n = recvfrom(us, reinterpret_cast<char *>(udp_rx.data()), static_cast<int>(udp_rx.size()), 0,
			                 reinterpret_cast<sockaddr *>(&from), &flen);
			if (n > 0 && from.sin_addr.s_addr == peer_ipv4_)
			{
				std::vector<uint8_t> sub(udp_rx.begin(), udp_rx.begin() + n);
				if (deserialize_from_headset(sub, pkt) && std::holds_alternative<wivrn::from_headset::handshake>(pkt))
				{
					peer_udp_port_ = ntohs(from.sin_port);
					has_udp_peer_ = true;
					got_stream_hs = true;
				}
			}
		}
		if (!got_stream_hs && FD_ISSET(ts, &rfds))
		{
			if (recv_tcp_packet(raw, 0) && deserialize_from_headset(raw, pkt) &&
			    std::holds_alternative<wivrn::from_headset::handshake>(pkt))
			{
				has_udp_peer_ = false;
				got_stream_hs = true;
			}
		}
	}
	if (!got_stream_hs)
		return false;

	// 6. Send second server handshake confirmation
	{
		wivrn::to_headset::handshake hs{};
		hs.stream_port = has_udp_peer_ ? int(stream_port) : -1;
		if (!send_tcp_packet(serialize_to_headset(hs)))
			return false;
	}

	// 7. Receive headset_info_packet
	if (!recv_tcp_packet(raw, 5000) || !deserialize_from_headset(raw, pkt))
		return false;
	if (!std::holds_alternative<wivrn::from_headset::headset_info_packet>(pkt))
		return false;
	const auto & info = std::get<wivrn::from_headset::headset_info_packet>(pkt);

	out_info.eye_width = info.stream_eye_width ? info.stream_eye_width : info.render_eye_width;
	out_info.eye_height = info.stream_eye_height ? info.stream_eye_height : info.render_eye_height;
	float chosen_hz = refresh_hz;
	if (info.settings.preferred_refresh_rate > 30.0f && info.settings.preferred_refresh_rate <= 240.0f)
	{
		chosen_hz = info.settings.preferred_refresh_rate;
	}
	else if (!info.available_refresh_rates.empty())
	{
		float best = 0.0f;
		float best_diff = 1e9f;
		for (float r: info.available_refresh_rates)
		{
			if (r > 30.0f && r <= 240.0f)
			{
				const float d = std::abs(r - refresh_hz);
				if (d < best_diff)
				{
					best_diff = d;
					best = r;
				}
			}
		}
		if (best > 30.0f)
			chosen_hz = best;
	}
	out_info.refresh_hz = chosen_hz;
	live_refresh_hz_.store(chosen_hz);
	user_present_.store(true);
	out_info.fovea_raw_size = info.pyrowave.fovea_raw_size;
	out_info.fovea_feather = info.pyrowave.fovea_feather;
	out_info.cpd_nyquist = info.pyrowave.cpd_nyquist;
	out_info.chroma_cpd_scale = info.pyrowave.chroma_cpd_scale;
	out_info.fovea_debug_box = info.pyrowave.fovea_debug_box;
	out_info.eye_gaze_supported = info.eye_gaze;
	out_info.speaker_supported = info.speaker.has_value();
	out_info.mic_supported = info.microphone.has_value();
	out_info.system_name = info.system_name;

	// 8. Send video_stream_description advertising 2 PyroWave eye streams
	{
		wivrn::to_headset::video_stream_description desc{};
		desc.width = static_cast<uint16_t>(eye_width_);
		desc.height = static_cast<uint16_t>(eye_height_);
		desc.codec = {wivrn::video_codec::pyrowave, wivrn::video_codec::pyrowave, wivrn::video_codec::raw};
		desc.frame_rate = out_info.refresh_hz;
		desc.refresh_rate = out_info.refresh_hz;
		if (!send_tcp_packet(serialize_to_headset(desc)))
			return false;
	}

	// 9. Send initial timesync_query
	{
		wivrn::to_headset::timesync_query tq{};
		tq.query = steady_now_ns();
		send_tcp_packet(serialize_to_headset(tq));
	}

	active_ = true;
	return true;
}

void WiVRnProtocolSession::run_receive_loop(
        std::atomic<bool> & running,
        std::function<void(const HeadsetPose &)> on_pose,
        std::function<void(int, const ControllerState &)> on_controller,
        std::function<void(std::span<const uint8_t>)> on_mic_pcm)
{
	SOCKET ts = static_cast<SOCKET>(tcp_sock_);
	SOCKET us = static_cast<SOCKET>(udp_sock_);
	std::vector<uint8_t> raw;
	std::vector<uint8_t> udp_rx(65536);
	HeadsetPose cur_pose{};
	auto last_ts_query = std::chrono::steady_clock::now();

	auto handle_packet = [&](const wivrn::from_headset::packets & pkt) {
		if (std::holds_alternative<wivrn::from_headset::timesync_response>(pkt))
		{
			const auto & tr = std::get<wivrn::from_headset::timesync_response>(pkt);
			const int64_t now_ns = steady_now_ns();
			const int64_t rtt = std::max<int64_t>(0, now_ns - tr.query);
			clock_offset_ns_ = tr.response - (tr.query + rtt / 2);
			const float inst_rtt_ms = float(rtt) / 1e6f;
			const float next_rtt = rtt_ms_.load() * 0.8f + inst_rtt_ms * 0.2f;
			rtt_ms_.store(next_rtt);
			float sc = congestion_scale_.load();
			if (inst_rtt_ms > 22.0f)
				sc = std::max(0.45f, sc * 0.85f);
			else if (next_rtt < 12.0f)
				sc = std::min(1.0f, sc + 0.04f);
			congestion_scale_.store(sc);
		}
		else if (std::holds_alternative<wivrn::audio_data>(pkt))
		{
			const auto & ad = std::get<wivrn::audio_data>(pkt);
			if (on_mic_pcm && !ad.payload.empty())
				on_mic_pcm(std::span<const uint8_t>(ad.payload.data(), ad.payload.size()));
		}
		else if (std::holds_alternative<wivrn::from_headset::feedback>(pkt))
		{
			const auto & fb = std::get<wivrn::from_headset::feedback>(pkt);
			if (fb.received_last_packet > fb.received_first_packet)
			{
				const float span_ms = float(fb.received_last_packet - fb.received_first_packet) / 1e6f;
				if (span_ms > 18.0f)
					congestion_scale_.store(std::max(0.45f, congestion_scale_.load() * 0.92f));
			}
		}
		else if (std::holds_alternative<wivrn::from_headset::tracking>(pkt))
		{
			const auto & tr = std::get<wivrn::from_headset::tracking>(pkt);
			// Extract per-eye asymmetric FOV tangents, IPD, and exact OpenXR per-eye poses/FOVs
			if (tr.views.size() >= 2)
			{
				{
					std::lock_guard<std::mutex> lk(telemetry_mtx_);
					for (int e = 0; e < 2; ++e)
					{
						cached_views_[e].pos[0] = tr.views[e].pose.position.x;
						cached_views_[e].pos[1] = tr.views[e].pose.position.y;
						cached_views_[e].pos[2] = tr.views[e].pose.position.z;
						cached_views_[e].quat[0] = tr.views[e].pose.orientation.x;
						cached_views_[e].quat[1] = tr.views[e].pose.orientation.y;
						cached_views_[e].quat[2] = tr.views[e].pose.orientation.z;
						cached_views_[e].quat[3] = tr.views[e].pose.orientation.w;
						cached_views_[e].angle_left = tr.views[e].fov.angleLeft;
						cached_views_[e].angle_right = tr.views[e].fov.angleRight;
						cached_views_[e].angle_up = tr.views[e].fov.angleUp;
						cached_views_[e].angle_down = tr.views[e].fov.angleDown;
					}
					has_cached_views_ = true;
				}
				for (int e = 0; e < 2; ++e)
				{
					cur_pose.eye_tangents[e][0] = std::abs(std::tan(tr.views[e].fov.angleLeft));
					cur_pose.eye_tangents[e][1] = std::abs(std::tan(tr.views[e].fov.angleRight));
					cur_pose.eye_tangents[e][2] = std::abs(std::tan(tr.views[e].fov.angleUp));
					cur_pose.eye_tangents[e][3] = std::abs(std::tan(tr.views[e].fov.angleDown));
				}
				const float dx = tr.views[1].pose.position.x - tr.views[0].pose.position.x;
				const float dy = tr.views[1].pose.position.y - tr.views[0].pose.position.y;
				const float dz = tr.views[1].pose.position.z - tr.views[0].pose.position.z;
				cur_pose.ipd_meters = std::sqrt(dx * dx + dy * dy + dz * dz);
			}

			bool pose_updated = false;
			bool ctrl_updated[2] = {false, false};
			for (const auto & dp: tr.device_poses)
			{
				if (dp.device == wivrn::device_id::HEAD)
				{
					cur_pose.pos[0] = dp.pose.position.x;
					cur_pose.pos[1] = dp.pose.position.y;
					cur_pose.pos[2] = dp.pose.position.z;
					cur_pose.quat[0] = dp.pose.orientation.w;
					cur_pose.quat[1] = dp.pose.orientation.x;
					cur_pose.quat[2] = dp.pose.orientation.y;
					cur_pose.quat[3] = dp.pose.orientation.z;
					cur_pose.timestamp_ns = static_cast<uint64_t>(std::max<int64_t>(0, tr.timestamp));
					pose_updated = true;
				}
				else if (dp.device == wivrn::device_id::EYE_GAZE)
				{
					// Project live eye-gaze forward vector (-Z rotated by gaze orientation) into eye UVs
					const float w = dp.pose.orientation.w, x = dp.pose.orientation.x,
					            y = dp.pose.orientation.y, z = dp.pose.orientation.z;
					const float gx = -2.0f * (x * z + w * y);
					const float gy = -2.0f * (y * z - w * x);
					const float gz = -(1.0f - 2.0f * (x * x + y * y));
					if (gz < -0.1f)
					{
						const float tx = gx / (-gz);
						const float ty = gy / (-gz);
						for (int e = 0; e < 2; ++e)
						{
							const float tL = cur_pose.eye_tangents[e][0] > 0.1f ? cur_pose.eye_tangents[e][0] : 1.0f;
							const float tR = cur_pose.eye_tangents[e][1] > 0.1f ? cur_pose.eye_tangents[e][1] : 1.0f;
							const float tT = cur_pose.eye_tangents[e][2] > 0.1f ? cur_pose.eye_tangents[e][2] : 1.0f;
							const float tB = cur_pose.eye_tangents[e][3] > 0.1f ? cur_pose.eye_tangents[e][3] : 1.0f;
							const float u = std::clamp((tx + tL) / (tL + tR), 0.05f, 0.95f);
							const float v = std::clamp((tT - ty) / (tT + tB), 0.05f, 0.95f);
							if (e == 0) { cur_pose.gaze_left[0] = u; cur_pose.gaze_left[1] = v; }
							else        { cur_pose.gaze_right[0] = u; cur_pose.gaze_right[1] = v; }
						}
						has_eye_gaze_.store(true);
					}
				}
				else if (dp.device == wivrn::device_id::LEFT_GRIP || dp.device == wivrn::device_id::RIGHT_GRIP)
				{
					int c = (dp.device == wivrn::device_id::LEFT_GRIP) ? 0 : 1;
					ctrl_[c].connected = true;
					ctrl_[c].grip_pos[0] = dp.pose.position.x;
					ctrl_[c].grip_pos[1] = dp.pose.position.y;
					ctrl_[c].grip_pos[2] = dp.pose.position.z;
					ctrl_[c].grip_quat[0] = dp.pose.orientation.w;
					ctrl_[c].grip_quat[1] = dp.pose.orientation.x;
					ctrl_[c].grip_quat[2] = dp.pose.orientation.y;
					ctrl_[c].grip_quat[3] = dp.pose.orientation.z;
					ctrl_[c].vel[0] = dp.linear_velocity.x;
					ctrl_[c].vel[1] = dp.linear_velocity.y;
					ctrl_[c].vel[2] = dp.linear_velocity.z;
					ctrl_[c].ang_vel[0] = dp.angular_velocity.x;
					ctrl_[c].ang_vel[1] = dp.angular_velocity.y;
					ctrl_[c].ang_vel[2] = dp.angular_velocity.z;
					ctrl_updated[c] = true;
				}
				else if (dp.device == wivrn::device_id::LEFT_AIM || dp.device == wivrn::device_id::RIGHT_AIM)
				{
					int c = (dp.device == wivrn::device_id::LEFT_AIM) ? 0 : 1;
					ctrl_[c].connected = true;
					ctrl_[c].aim_pos[0] = dp.pose.position.x;
					ctrl_[c].aim_pos[1] = dp.pose.position.y;
					ctrl_[c].aim_pos[2] = dp.pose.position.z;
					ctrl_[c].aim_quat[0] = dp.pose.orientation.w;
					ctrl_[c].aim_quat[1] = dp.pose.orientation.x;
					ctrl_[c].aim_quat[2] = dp.pose.orientation.y;
					ctrl_[c].aim_quat[3] = dp.pose.orientation.z;
					ctrl_updated[c] = true;
				}
			}
			if (pose_updated && on_pose)
				on_pose(cur_pose);
			for (int c = 0; c < 2; ++c)
				if (ctrl_updated[c] && on_controller)
					on_controller(c, ctrl_[c]);
		}
		else if (std::holds_alternative<wivrn::from_headset::inputs>(pkt))
		{
			const auto & in = std::get<wivrn::from_headset::inputs>(pkt);
			bool dirty[2] = {false, false};
			for (const auto & v: in.values)
			{
				using id = wivrn::device_id;
				switch (v.id)
				{
					case id::LEFT_TRIGGER_VALUE:  ctrl_[0].trigger = v.value; dirty[0] = true; break;
					case id::LEFT_TRIGGER_CLICK:  ctrl_[0].trigger_click = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_TRIGGER_TOUCH:  ctrl_[0].trigger_touch = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_SQUEEZE_VALUE:  ctrl_[0].squeeze = v.value; dirty[0] = true; break;
					case id::LEFT_SQUEEZE_CLICK:  ctrl_[0].squeeze_click = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_SQUEEZE_TOUCH:  ctrl_[0].squeeze_touch = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_THUMBSTICK_X:   ctrl_[0].thumbstick_x = v.value; dirty[0] = true; break;
					case id::LEFT_THUMBSTICK_Y:   ctrl_[0].thumbstick_y = v.value; dirty[0] = true; break;
					case id::LEFT_THUMBSTICK_CLICK: ctrl_[0].thumbstick_click = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_THUMBSTICK_TOUCH: ctrl_[0].thumbstick_touch = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_THUMBREST_TOUCH: ctrl_[0].thumbrest_touch = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_X_CLICK:        ctrl_[0].btn_a = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_X_TOUCH:        ctrl_[0].btn_a_touch = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_Y_CLICK:        ctrl_[0].btn_b = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_Y_TOUCH:        ctrl_[0].btn_b_touch = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_MENU_CLICK:     ctrl_[0].btn_menu = v.value > 0.5f; dirty[0] = true; break;
					case id::LEFT_SYSTEM_CLICK:   ctrl_[0].btn_system = v.value > 0.5f; dirty[0] = true; break;

					case id::RIGHT_TRIGGER_VALUE: ctrl_[1].trigger = v.value; dirty[1] = true; break;
					case id::RIGHT_TRIGGER_CLICK: ctrl_[1].trigger_click = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_TRIGGER_TOUCH: ctrl_[1].trigger_touch = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_SQUEEZE_VALUE: ctrl_[1].squeeze = v.value; dirty[1] = true; break;
					case id::RIGHT_SQUEEZE_CLICK: ctrl_[1].squeeze_click = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_SQUEEZE_TOUCH: ctrl_[1].squeeze_touch = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_THUMBSTICK_X:  ctrl_[1].thumbstick_x = v.value; dirty[1] = true; break;
					case id::RIGHT_THUMBSTICK_Y:  ctrl_[1].thumbstick_y = v.value; dirty[1] = true; break;
					case id::RIGHT_THUMBSTICK_CLICK: ctrl_[1].thumbstick_click = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_THUMBSTICK_TOUCH: ctrl_[1].thumbstick_touch = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_THUMBREST_TOUCH: ctrl_[1].thumbrest_touch = v.value > 0.5f; dirty[1] = true; break;
					case id::A_CLICK:             ctrl_[1].btn_a = v.value > 0.5f; dirty[1] = true; break;
					case id::A_TOUCH:             ctrl_[1].btn_a_touch = v.value > 0.5f; dirty[1] = true; break;
					case id::B_CLICK:             ctrl_[1].btn_b = v.value > 0.5f; dirty[1] = true; break;
					case id::B_TOUCH:             ctrl_[1].btn_b_touch = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_MENU_CLICK:    ctrl_[1].btn_menu = v.value > 0.5f; dirty[1] = true; break;
					case id::RIGHT_SYSTEM_CLICK:  ctrl_[1].btn_system = v.value > 0.5f; dirty[1] = true; break;
					default: break;
				}
			}
			for (int c = 0; c < 2; ++c)
				if (dirty[c] && on_controller)
					on_controller(c, ctrl_[c]);
		}
		else if (std::holds_alternative<wivrn::from_headset::refresh_rate_changed>(pkt))
		{
			const auto & rr = std::get<wivrn::from_headset::refresh_rate_changed>(pkt);
			if (rr.to > 30.0f && rr.to <= 240.0f)
				live_refresh_hz_.store(rr.to);
		}
		else if (std::holds_alternative<wivrn::from_headset::user_presence_changed>(pkt))
		{
			const auto & up = std::get<wivrn::from_headset::user_presence_changed>(pkt);
			user_present_.store(up.present);
		}
		else if (std::holds_alternative<wivrn::from_headset::battery>(pkt))
		{
			const auto & b = std::get<wivrn::from_headset::battery>(pkt);
			int idx = -1;
			if (b.device == wivrn::device_id::HEAD) idx = 0;
			else if (b.device == wivrn::device_id::LEFT_CONTROLLER) idx = 1;
			else if (b.device == wivrn::device_id::RIGHT_CONTROLLER) idx = 2;
			if (idx >= 0 && b.charge.has_value())
			{
				std::lock_guard<std::mutex> lk(telemetry_mtx_);
				battery_[idx].valid = true;
				battery_[idx].charge = std::clamp(*b.charge, 0.0f, 1.0f);
				battery_[idx].charging = b.charging;
			}
		}
	};

	while (running.load() && active_.load())
	{
		const auto now = std::chrono::steady_clock::now();
		if (now - last_ts_query >= std::chrono::seconds(2))
		{
			wivrn::to_headset::timesync_query tq{};
			tq.query = steady_now_ns();
			std::lock_guard<std::mutex> lk(send_mtx_);
			send_tcp_packet(serialize_to_headset(tq));
			last_ts_query = now;
		}

		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(ts, &rfds);
		if (has_udp_peer_ && us != INVALID_SOCKET)
			FD_SET(us, &rfds);

		timeval tv{0, 50'000};
		int r = select(0, &rfds, nullptr, nullptr, &tv);
		if (r < 0)
			break;
		if (r == 0)
			continue;

		if (has_udp_peer_ && us != INVALID_SOCKET && FD_ISSET(us, &rfds))
		{
			sockaddr_in from{};
			int flen = sizeof(from);
			int n = recvfrom(us, reinterpret_cast<char *>(udp_rx.data()), static_cast<int>(udp_rx.size()), 0,
			                 reinterpret_cast<sockaddr *>(&from), &flen);
			if (n > 0 && from.sin_addr.s_addr == peer_ipv4_)
			{
				std::vector<uint8_t> sub(udp_rx.begin(), udp_rx.begin() + n);
				wivrn::from_headset::packets pkt;
				if (deserialize_from_headset(sub, pkt))
					handle_packet(pkt);
			}
		}

		if (FD_ISSET(ts, &rfds))
		{
			if (!recv_tcp_packet(raw, 0))
				break;
			wivrn::from_headset::packets pkt;
			if (deserialize_from_headset(raw, pkt))
				handle_packet(pkt);
		}
	}

	active_ = false;
}

int64_t WiVRnProtocolSession::predict_display_time_ns() const
{
	return steady_now_ns() + clock_offset_ns_.load() + 11'000'000;
}

bool WiVRnProtocolSession::send_video_frame(
        uint8_t stream_idx,
        uint64_t frame_idx,
        std::span<const uint8_t> pyrx_bytes,
        const HeadsetPose & pose,
        int64_t display_time_ns)
{
	if (!active_.load() || pyrx_bytes.empty())
		return false;

	std::lock_guard<std::mutex> lk(send_mtx_);
	constexpr size_t kMaxShardBytes = 1380;
	const size_t total = pyrx_bytes.size();
	const uint16_t shard_count = static_cast<uint16_t>((total + kMaxShardBytes - 1) / kMaxShardBytes);
	const int64_t now_ns = steady_now_ns() + clock_offset_ns_.load();
	const int64_t frame_display_time = (display_time_ns != 0) ? display_time_ns : (now_ns + 11'000'000);

	// Smooth UDP pacing: avoid 7+ Gbps micro-bursts that overflow Linux's default 212 KB rmem_max on Wi-Fi.
	// Target ~380 Mbps wire pacing (~29 us per 1380 B shard), capped at 3.8 ms total per eye for 90 Hz headroom.
	const auto t_pace_start = std::chrono::steady_clock::now();
	const double target_us_per_shard = (shard_count > 1)
	                                           ? std::min(29.0, 3800.0 / double(shard_count - 1))
	                                           : 0.0;

	for (uint16_t idx = 0; idx < shard_count; ++idx)
	{
		const size_t off = size_t(idx) * kMaxShardBytes;
		const size_t len = std::min(kMaxShardBytes, total - off);

		wivrn::to_headset::video_stream_data_shard shard{};
		shard.stream_item_idx = stream_idx;
		shard.frame_idx = frame_idx;
		shard.shard_idx = idx;
		shard.payload = std::span<uint8_t>(const_cast<uint8_t *>(pyrx_bytes.data() + off), len);

		if (idx == 0)
		{
			wivrn::to_headset::video_stream_data_shard::view_info_t vi{};
			vi.display_time = frame_display_time;
			bool use_cached = false;
			CachedEyeView cv[2]{};
			{
				std::lock_guard<std::mutex> tlk(telemetry_mtx_);
				if (has_cached_views_)
				{
					use_cached = true;
					cv[0] = cached_views_[0];
					cv[1] = cached_views_[1];
				}
			}
			float hw = pose.quat[0], hx = pose.quat[1], hy = pose.quat[2], hz = pose.quat[3];
			const float hlen = std::sqrt(hw * hw + hx * hx + hy * hy + hz * hz);
			if (hlen > 1e-5f) { hw /= hlen; hx /= hlen; hy /= hlen; hz /= hlen; }
			else { hw = 1.0f; hx = hy = hz = 0.0f; }
			for (int e = 0; e < 2; ++e)
			{
				// Compose head world pose * head-local eye pose (tr.views[e].pose is in XR_REFERENCE_SPACE_TYPE_VIEW)
				const float lx = use_cached ? cv[e].pos[0] : ((e == 0 ? -0.5f : 0.5f) * (pose.ipd_meters > 0.04f ? pose.ipd_meters : 0.063f));
				const float ly = use_cached ? cv[e].pos[1] : 0.0f;
				const float lz = use_cached ? cv[e].pos[2] : 0.0f;
				const float tx = 2.0f * (hy * lz - hz * ly);
				const float ty = 2.0f * (hz * lx - hx * lz);
				const float tz = 2.0f * (hx * ly - hy * lx);
				vi.pose[e].position = {
				        pose.pos[0] + lx + hw * tx + (hy * tz - hz * ty),
				        pose.pos[1] + ly + hw * ty + (hz * tx - hx * tz),
				        pose.pos[2] + lz + hw * tz + (hx * ty - hy * tx),
				};

				float qx = use_cached ? cv[e].quat[0] : 0.0f;
				float qy = use_cached ? cv[e].quat[1] : 0.0f;
				float qz = use_cached ? cv[e].quat[2] : 0.0f;
				float qw = use_cached ? cv[e].quat[3] : 1.0f;
				const float qlen = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
				if (qlen > 1e-5f) { qx /= qlen; qy /= qlen; qz /= qlen; qw /= qlen; }
				else { qx = qy = qz = 0.0f; qw = 1.0f; }
				vi.pose[e].orientation = {
				        hw * qx + hx * qw + hy * qz - hz * qy,
				        hw * qy - hx * qz + hy * qw + hz * qx,
				        hw * qz + hx * qy - hy * qx + hz * qw,
				        hw * qw - hx * qx - hy * qy - hz * qz,
				};

				if (use_cached)
				{
					vi.fov[e].angleLeft = cv[e].angle_left;
					vi.fov[e].angleRight = cv[e].angle_right;
					vi.fov[e].angleUp = cv[e].angle_up;
					vi.fov[e].angleDown = cv[e].angle_down;
				}
				else
				{
					vi.fov[e].angleLeft = -std::atan(pose.eye_tangents[e][0] > 0.1f ? pose.eye_tangents[e][0] : 1.0f);
					vi.fov[e].angleRight = std::atan(pose.eye_tangents[e][1] > 0.1f ? pose.eye_tangents[e][1] : 1.0f);
					vi.fov[e].angleUp = std::atan(pose.eye_tangents[e][2] > 0.1f ? pose.eye_tangents[e][2] : 1.0f);
					vi.fov[e].angleDown = -std::atan(pose.eye_tangents[e][3] > 0.1f ? pose.eye_tangents[e][3] : 1.0f);
				}
				// Uniform 1:1 foveation grid (odd-length vector required by WiVRn stream_defoveator)
				vi.foveation[e].x = {static_cast<uint16_t>(eye_width_)};
				vi.foveation[e].y = {static_cast<uint16_t>(eye_height_)};
			}
			vi.alpha = false;
			shard.view_info = vi;
		}
		if (idx + 1 == shard_count)
		{
			wivrn::to_headset::video_stream_data_shard::timing_info_t ti{};
			ti.encode_begin = now_ns - 2'000'000;
			ti.encode_end = now_ns - 500'000;
			ti.send_begin = now_ns;
			ti.send_end = now_ns;
			shard.timing_info = ti;
		}

		auto serialized = serialize_to_headset(shard);
		if (!send_udp_packet(serialized))
			return false;

		if (has_udp_peer_ && idx + 1 < shard_count && target_us_per_shard > 0.5)
		{
			const auto next_due = t_pace_start + std::chrono::microseconds(
			                                             static_cast<int64_t>(double(idx + 1) * target_us_per_shard));
			while (std::chrono::steady_clock::now() < next_due)
				YieldProcessor();
		}
	}
	return true;
}

bool WiVRnProtocolSession::send_haptic(int hand, float duration_sec, float frequency_hz, float amplitude)
{
	if (!active_.load())
		return false;
	std::lock_guard<std::mutex> lk(send_mtx_);
	wivrn::to_headset::haptics h{};
	h.id = (hand == 0) ? wivrn::device_id::LEFT_CONTROLLER_HAPTIC : wivrn::device_id::RIGHT_CONTROLLER_HAPTIC;
	h.duration = std::chrono::nanoseconds(static_cast<int64_t>(std::max(0.0f, duration_sec) * 1e9f));
	h.frequency = frequency_hz;
	h.amplitude = std::clamp(amplitude, 0.0f, 1.0f);
	return send_tcp_packet(serialize_to_headset(h));
}

bool WiVRnProtocolSession::send_audio_description(uint32_t sample_rate, uint8_t channels, bool enable_mic)
{
	if (!active_.load())
		return false;
	std::lock_guard<std::mutex> lk(send_mtx_);
	wivrn::to_headset::audio_stream_description desc{};
	desc.speaker = wivrn::to_headset::audio_stream_description::device{channels, sample_rate};
	if (enable_mic)
		desc.microphone = wivrn::to_headset::audio_stream_description::device{1, 48000};
	return send_tcp_packet(serialize_to_headset(desc));
}

bool WiVRnProtocolSession::send_audio(std::span<const uint8_t> pcm_s16le)
{
	if (!active_.load() || pcm_s16le.empty())
		return false;
	std::lock_guard<std::mutex> lk(send_mtx_);
	wivrn::audio_data pkt{};
	pkt.timestamp = steady_now_ns() + clock_offset_ns_.load();
	pkt.payload = std::span<uint8_t>(const_cast<uint8_t *>(pcm_s16le.data()), pcm_s16le.size());
	return send_udp_packet(serialize_to_headset(pkt));
}

void WiVRnProtocolSession::close()
{
	active_ = false;
	has_eye_gaze_.store(false);
	tcp_sock_ = ~uintptr_t(0);
	udp_sock_ = ~uintptr_t(0);
	has_udp_peer_ = false;
}

} // namespace wivrn_win
