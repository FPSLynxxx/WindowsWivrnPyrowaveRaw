#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

namespace wivrn_win
{

/// Babble-Frame-Runtime & OpenXR Eye-Gaze -> VRCFaceTracking (VRCFT) OSC Bridge.
/// 1. Listens on UDP relay port (default 9759) and forwards any Babble-Frame-Runtime OSC
///    datagrams byte-for-byte to local VRCFaceTracking (127.0.0.1:8888).
/// 2. Optionally emits live WiVRn EYE_GAZE (normalized [0..1]) in Baballonia OSC format
///    (/LeftEyeX, /LeftEyeY, /RightEyeX, /RightEyeY) to 127.0.0.1:8888 when Babble
///    isn't actively streaming on the relay port.
class VrcftOscBridge
{
public:
	VrcftOscBridge() = default;
	~VrcftOscBridge();

	VrcftOscBridge(const VrcftOscBridge &) = delete;
	VrcftOscBridge & operator=(const VrcftOscBridge &) = delete;

	bool start(uint16_t relay_port = 9759, uint16_t vrcft_port = 8888);
	void stop();

	void set_enabled(bool enabled) { enabled_.store(enabled); }
	bool is_enabled() const { return enabled_.load(); }

	/// Emits eye-gaze normalized UVs [0..1] in Baballonia OSC format to 127.0.0.1:vrcft_port_.
	void emit_eye_gaze(float left_u, float left_v, float right_u, float right_v);

private:
	void relay_loop();
	void send_osc_float(const char * address, float value);

	std::atomic<bool> running_{false};
	std::atomic<bool> enabled_{true};
	std::atomic<uint64_t> last_relay_ms_{0};
	uint16_t relay_port_ = 9759;
	uint16_t vrcft_port_ = 8888;
	uintptr_t rx_sock_ = ~uintptr_t(0);
	uintptr_t tx_sock_ = ~uintptr_t(0);
	std::mutex tx_mtx_;
	std::thread thread_;
};

} // namespace wivrn_win
