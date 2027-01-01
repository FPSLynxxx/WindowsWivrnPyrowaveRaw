#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace wivrn_win
{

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

	bool start(uint16_t port, bool tcp_only);
	void stop();

	bool is_connected() const { return connected_.load(); }
	HeadsetPose latest_pose() const;

	/// Fragments and transmits a PYRW hybrid frame over UDP (or TCP if tcp_only).
	bool send_frame(uint8_t stream_idx, uint64_t frame_idx, std::span<const uint8_t> frame_bytes);

private:
	void accept_loop();

	uint16_t port_ = 9757;
	bool tcp_only_ = false;
	std::atomic<bool> running_{false};
	std::atomic<bool> connected_{false};

	uintptr_t listen_sock_ = ~uintptr_t(0);
	uintptr_t client_tcp_ = ~uintptr_t(0);
	uintptr_t udp_sock_ = ~uintptr_t(0);
	uint32_t peer_ipv4_ = 0;
	uint16_t peer_udp_port_ = 9757;

	mutable std::mutex pose_mtx_;
	HeadsetPose pose_;
	std::mutex send_mtx_;
	std::vector<uint8_t> shard_buf_;
	std::thread worker_;
};

} // namespace wivrn_win
