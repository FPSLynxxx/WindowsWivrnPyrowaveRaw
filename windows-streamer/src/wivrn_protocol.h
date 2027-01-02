#pragma once

#include "net_transport.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace wivrn_win
{

/// Full WiVRn protocol v2 session handler for Windows SteamVR driver.
/// Allows stock Steam Frame (Linux ARM64), Linux Desktop, and Android WiVRn clients
/// to connect directly to Windows SteamVR over TCP/UDP 9757 with PyroWave + RAW Fovea,
/// live eye-tracked gaze, and full 6DOF OpenVR Left/Right controllers.
class WiVRnProtocolSession
{
public:
	WiVRnProtocolSession() = default;
	~WiVRnProtocolSession();

	WiVRnProtocolSession(const WiVRnProtocolSession &) = delete;
	WiVRnProtocolSession & operator=(const WiVRnProtocolSession &) = delete;

	/// Returns the exact compile-time WiVRn protocol_version hash from common/protocol_version.h.
	static uint64_t protocol_version();

	/// Peeks the first bytes of an accepted TCP socket to check if the peer is a stock WiVRn client.
	static bool peek_is_wivrn_client(uintptr_t tcp_sock);

	/// Runs the full WiVRn handshake (encryption_disabled on LAN) on `tcp_sock` and `udp_sock`.
	/// On success, populates `out_info` and prepares the session to send PYRX video shards
	/// and receive tracking/input packets.
	bool handshake(
	        uintptr_t tcp_sock,
	        uintptr_t udp_sock,
	        uint16_t stream_port,
	        bool tcp_only,
	        uint32_t eye_width,
	        uint32_t eye_height,
	        float refresh_hz,
	        WiVRnClientInfo & out_info);

	/// Blocking receive loop (call from NetTransport accept thread) until client disconnects.
	void run_receive_loop(
	        std::atomic<bool> & running,
	        std::function<void(const HeadsetPose &)> on_pose,
	        std::function<void(int, const ControllerState &)> on_controller,
	        std::function<void(std::span<const uint8_t>)> on_mic_pcm = nullptr);

	/// Sends one encoded PYRX eye frame sharded as `wivrn::to_headset::video_stream_data_shard`.
	/// `rendered_pose` and `display_time_ns` should be frozen once per stereo pair so L/R eyes share identical view_info.
	bool send_video_frame(
	        uint8_t stream_idx,
	        uint64_t frame_idx,
	        std::span<const uint8_t> pyrx_bytes,
	        const HeadsetPose & rendered_pose,
	        int64_t display_time_ns = 0);

	/// Estimates a headset-clock display timestamp for the current stereo frame.
	int64_t predict_display_time_ns() const;

	/// Sends controller haptic rumble (`wivrn::to_headset::haptics`) to Left (0) or Right (1) hand.
	bool send_haptic(int hand, float duration_sec, float frequency_hz, float amplitude);

	/// Sends stereo 16-bit signed PCM audio chunk (`wivrn::audio_data`) to headset speaker.
	bool send_audio(std::span<const uint8_t> pcm_s16le);

	/// Advertises speaker (and optional microphone) stream description to headset after handshake.
	bool send_audio_description(uint32_t sample_rate, uint8_t channels, bool enable_mic = false);

	float rtt_ms() const { return rtt_ms_.load(); }
	float congestion_scale() const { return congestion_scale_.load(); }
	float live_refresh_hz() const { return live_refresh_hz_.load(); }
	bool user_present() const { return user_present_.load(); }
	bool has_eye_gaze() const { return has_eye_gaze_.load(); }
	BatteryState battery(int idx) const
	{
		if (idx < 0 || idx > 2)
			return {};
		std::lock_guard<std::mutex> lk(telemetry_mtx_);
		return battery_[idx];
	}
	EyeLocalPose eye_local_pose(int eye) const
	{
		if (eye < 0 || eye > 1)
			return {};
		std::lock_guard<std::mutex> lk(telemetry_mtx_);
		EyeLocalPose out{};
		if (!has_cached_views_)
			return out;
		out.valid = true;
		for (int i = 0; i < 3; ++i) out.pos[i] = cached_views_[eye].pos[i];
		for (int i = 0; i < 4; ++i) out.quat[i] = cached_views_[eye].quat[i];
		return out;
	}

	bool is_active() const { return active_.load(); }
	void close();

private:
	bool send_tcp_packet(const std::vector<uint8_t> & serialized);
	bool send_udp_packet(const std::vector<uint8_t> & serialized);
	bool recv_tcp_packet(std::vector<uint8_t> & out_payload, int timeout_ms);

	std::atomic<bool> active_{false};
	std::mutex send_mtx_;
	uintptr_t tcp_sock_ = ~uintptr_t(0);
	uintptr_t udp_sock_ = ~uintptr_t(0);
	bool has_udp_peer_ = false;
	uint32_t peer_ipv4_ = 0;
	uint16_t peer_udp_port_ = 0;
	std::atomic<int64_t> clock_offset_ns_{0};
	std::atomic<float> rtt_ms_{6.0f};
	std::atomic<float> congestion_scale_{1.0f};
	std::atomic<float> live_refresh_hz_{0.0f};
	std::atomic<bool> user_present_{true};
	std::atomic<bool> has_eye_gaze_{false};
	mutable std::mutex telemetry_mtx_;
	BatteryState battery_[3]{};
	struct CachedEyeView
	{
		float pos[3] = {};
		float quat[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // x, y, z, w (OpenXR order)
		float angle_left = -0.8f;
		float angle_right = 0.8f;
		float angle_up = 0.8f;
		float angle_down = -0.8f;
	};
	bool has_cached_views_ = false;
	CachedEyeView cached_views_[2]{};
	uint32_t eye_width_ = 2160;
	uint32_t eye_height_ = 2160;
	ControllerState ctrl_[2]{};
};

} // namespace wivrn_win
