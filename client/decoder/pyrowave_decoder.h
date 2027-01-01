/*
 * WiVRn VR streaming — PyroWave VR ultra-low-latency Vulkan wavelet decoder
 * Integrates webhead2oo9/pyrowave-vr (MIT) into WiVRn (GPLv3).
 */

#pragma once

#include "wivrn_config.h"

#if WIVRN_USE_PYROWAVE

#include "decoder.h"
#include "vk/allocation.h"

#include <vulkan/vulkan.h>
#include <pyrowave.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace wivrn
{

class pyrowave_decoder : public decoder
{
private:
	static const int image_count = 5;
	struct image
	{
		image_allocation image;
		vk::raii::ImageView view_full = nullptr;
		vk::ImageLayout current_layout = vk::ImageLayout::eUndefined;
		std::atomic_bool free = true;
		vk::raii::Semaphore semaphore = nullptr;
		uint64_t semaphore_val = 0;
	};

	vk::raii::Device & device;
	uint8_t bit_depth;
	vk::raii::SamplerYcbcrConversion ycbcr_conversion;
	vk::raii::Sampler sampler_;

	vk::raii::CommandPool command_pool;
	vk::CommandBuffer cmd;
	vk::raii::Fence fence;

	uint8_t stream_index;
	const vk::Extent2D extent;

	std::array<image, image_count> image_pool;
	std::array<buffer_allocation, 2> staging;

	std::weak_ptr<scenes::stream> weak_scene;
	shard_accumulator * accumulator;

	::pyrowave_device pw_device = nullptr;
	::pyrowave_decoder pw_decoder = nullptr;

	uint64_t current_frame = 0;
	std::vector<uint8_t> frame_bytes;

	// Scratch planar chroma buffers for interleaving YUV420P -> NV12 / YUV420P10 -> P010
	std::vector<uint8_t> scratch_cb_8;
	std::vector<uint8_t> scratch_cr_8;
	std::vector<uint8_t> scratch_unwarp_y;
	std::vector<uint8_t> scratch_unwarp_cb;
	std::vector<uint8_t> scratch_unwarp_cr;
	std::vector<uint16_t> scratch_y_10;
	std::vector<uint16_t> scratch_cb_10;
	std::vector<uint16_t> scratch_cr_10;

public:
	struct live_stats
	{
		float decode_ms = 0.0f;
		uint64_t frames_decoded = 0;
		uint64_t frames_dropped = 0;
		float periph_mbps = 0.0f;
		float raw_fovea_mbps = 0.0f;
		bool rgb444 = false;
		bool warped = false;
	};
	static live_stats get_live_stats();

	pyrowave_decoder(vk::raii::Device & device,
	                 vk::raii::PhysicalDevice & physical_device,
	                 uint32_t vk_queue_family_index,
	                 const wivrn::to_headset::video_stream_description & description,
	                 uint8_t stream_index,
	                 std::weak_ptr<scenes::stream> scene,
	                 shard_accumulator * accumulator);
	~pyrowave_decoder() override;

	void push_data(std::span<std::span<const uint8_t>> data, uint64_t frame_index, bool partial) override;

	void frame_completed(
	        const wivrn::from_headset::feedback & feedback,
	        const wivrn::to_headset::video_stream_data_shard::view_info_t & view_info) override;

	vk::Sampler sampler() override
	{
		return *sampler_;
	}

private:
	// Async 1-deep latest-frame decode worker (keeps network_thread non-blocking for UDP recv)
	struct pending_frame
	{
		std::vector<uint8_t> bytes;
		wivrn::from_headset::feedback feedback;
		wivrn::to_headset::video_stream_data_shard::view_info_t view_info;
	};
	std::mutex queue_mtx;
	std::condition_variable queue_cv;
	std::optional<pending_frame> pending;
	bool stop_thread = false;
	std::thread decode_thread;

	void decode_worker_loop();
	void decode_and_submit(pending_frame && job);
	image * get_free();
};

} // namespace wivrn

#endif // WIVRN_USE_PYROWAVE
