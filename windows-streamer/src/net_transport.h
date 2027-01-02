#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace wivrn_win
{

class MdnsAdvertiser;
class WiVRnProtocolSession;
class WasapiLoopbackCapture;
class WasapiVirtualMicSink;

struct ControllerState
{
	bool connected = false;
	float grip_pos[3] = {0.0f, 1.0f, -0.3f};
	float grip_quat[4] = {1.0f, 0.0f, 0.0f, 0.0f}; // w, x, y, z
	float vel[3] = {0.0f, 0.0f, 0.0f};             // linear velocity (m/s)
	float ang_vel[3] = {0.0f, 0.0f, 0.0f};         // angular velocity (rad/s)
	float aim_pos[3] = {0.0f, 1.0f, -0.3f};
	float aim_quat[4] = {1.0f, 0.0f, 0.0f, 0.0f};
	float trigger = 0.0f;
	float squeeze = 0.0f;
	float thumbstick_x = 0.0f;
	float thumbstick_y = 0.0f;
	bool thumbstick_click = false;
	bool thumbstick_touch = false;
	bool trigger_click = false;
	bool trigger_touch = false;
	bool squeeze_click = false;
	bool squeeze_touch = false;
	bool btn_a = false; // A (right) / X (left)
	bool btn_a_touch = false;
	bool btn_b = false; // B (right) / Y (left)
	bool btn_b_touch = false;
	bool thumbrest_touch = false;
	bool btn_menu = false;
	bool btn_system = false;
};

struct BatteryState
{
	bool valid = false;
	float charge = 1.0f; // [0..1]
	bool charging = false;
};

struct EyeLocalPose
{
	bool valid = false;
	float pos[3] = {};
	float quat[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // x, y, z, w (OpenXR order)
};

struct WiVRnClientInfo
{
	uint32_t eye_width = 0;
	uint32_t eye_height = 0;
	float refresh_hz = 90.0f;
	uint16_t fovea_raw_size = 256;
	uint16_t fovea_feather = 16;
	float cpd_nyquist = 22.0f;
	float chroma_cpd_scale = 1.25f;
	bool fovea_debug_box = false;
	bool eye_gaze_supported = false;
	bool speaker_supported = false;
	bool mic_supported = false;
	std::string system_name;
};

#pragma pack(push, 1)
struct HeadsetPose
{
	float pos[3] = {0.0f, 1.6f, 0.0f};
	float quat[4] = {1.0f, 0.0f, 0.0f, 0.0f}; // w, x, y, z
	float gaze_left[2] = {0.5f, 0.5f};        // normalized [0..1]
	float gaze_right[2] = {0.5f, 0.5f};       // normalized [0..1]
	uint64_t timestamp_ns = 0;
	// Native client asymmetric FOV tangents [left, right, top, bottom] (positive magnitudes; 0 = use driver default)
	float eye_tangents[2][4] = {};
	float ipd_meters = 0.0f;                  // Native client IPD in meters (0 = use driver default)
};
#pragma pack(pop)
static_assert(sizeof(HeadsetPose) == 88, "HeadsetPose must match 88-byte wire layout");

#pragma pack(push, 1)
struct ShardHeader
{
	uint32_t magic;       // 0x5756524E ("WVRN")
	uint8_t stream_idx;   // 0 = left eye, 1 = right eye
	uint8_t flags;        // bit 0 = end_of_frame
	uint16_t shard_idx;
	uint16_t shard_count;
	uint16_t payload_len;
	uint64_t frame_idx;
};
#pragma pack(pop)

class NetTransport
{
public:
	NetTransport();
	~NetTransport();

	void set_stream_dims(uint32_t eye_width, uint32_t eye_height, float refresh_hz);
	bool start(uint16_t port, bool tcp_only);
	void stop();

	bool is_connected() const { return connected_.load(); }
	bool is_wivrn_client() const { return is_wivrn_client_.load(); }
	HeadsetPose latest_pose() const;
	ControllerState latest_controller(int hand) const;
	WiVRnClientInfo wivrn_info() const;

	/// Fragments and transmits a PYRW/PYRX hybrid frame over UDP (or TCP if tcp_only),
	/// using either stock WiVRn protocol v2 shards or Apple Vision Pro WVRN shards.
	/// `rendered_pose` and `display_time_ns` are frozen by the caller across L/R eyes.
	bool send_frame(
	        uint8_t stream_idx,
	        uint64_t frame_idx,
	        std::span<const uint8_t> frame_bytes,
	        const HeadsetPose & rendered_pose,
	        int64_t display_time_ns = 0);

	/// Estimates a headset-clock display timestamp to freeze once per stereo frame.
	int64_t predict_display_time_ns() const;

	/// Forwards OpenVR controller haptic vibration to connected WiVRn headset.
	void send_haptic(int hand, float duration_sec, float frequency_hz, float amplitude);

	/// Live toggle for WASAPI loopback PC audio streaming to headset.
	void set_audio_enabled(bool enabled) { audio_enabled_.store(enabled); }
	void set_mic_enabled(bool enabled) { mic_enabled_.store(enabled); }

	/// Live WiVRn network RTT (ms) and dynamic Wi-Fi congestion multiplier [0.45..1.0].
	float rtt_ms() const;
	float congestion_scale() const;

	/// Live auto-synced headset telemetry (refresh rate, proximity, eye-gaze validity, HMD/L/R battery, eye-to-head canting).
	float live_refresh_hz() const;
	bool user_present() const;
	bool has_eye_gaze() const;
	BatteryState battery(int idx) const; // 0=HMD, 1=Left, 2=Right
	EyeLocalPose eye_local_pose(int eye) const; // 0=Left, 1=Right

	/// Returns human-readable peer IPv4 string (e.g. "192.168.1.142") when connected.
	std::string peer_ip_string() const;

private:
	void accept_loop();

	uint16_t port_ = 9757;
	bool tcp_only_ = false;
	uint32_t eye_width_ = 2160;
	uint32_t eye_height_ = 2160;
	float refresh_hz_ = 90.0f;
	std::atomic<bool> running_{false};
	std::atomic<bool> connected_{false};
	std::atomic<bool> is_wivrn_client_{false};
	std::atomic<bool> avp_has_gaze_{false};
	std::atomic<bool> audio_enabled_{true};
	std::atomic<bool> mic_enabled_{true};

	uintptr_t listen_sock_ = ~uintptr_t(0);
	uintptr_t client_tcp_ = ~uintptr_t(0);
	uintptr_t udp_sock_ = ~uintptr_t(0);
	uint32_t peer_ipv4_ = 0;
	uint16_t peer_udp_port_ = 9757;

	mutable std::mutex pose_mtx_;
	HeadsetPose pose_;
	ControllerState controllers_[2]{};
	WiVRnClientInfo wivrn_info_{};
	std::mutex send_mtx_;
	std::vector<uint8_t> shard_buf_;
	std::unique_ptr<MdnsAdvertiser> mdns_;
	std::unique_ptr<WiVRnProtocolSession> wivrn_;
	std::unique_ptr<WasapiLoopbackCapture> audio_cap_;
	std::unique_ptr<WasapiVirtualMicSink> mic_sink_;
	std::thread worker_;
};

} // namespace wivrn_win
