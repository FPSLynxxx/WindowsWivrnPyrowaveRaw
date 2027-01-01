/*
 * WiVRn VR streaming — PyroWave VR ultra-low-latency Vulkan wavelet encoder
 * Integrates webhead2oo9/pyrowave-vr (MIT) into WiVRn (GPLv3).
 */

#pragma once

#include "wivrn_config.h"

#if WIVRN_USE_PYROWAVE

#include "video_encoder.h"
#include "vk/allocation.h"

#include <vulkan/vulkan.h>
#include <pyrowave.h>

#include <array>
#include <cstdint>
#include <vector>

namespace wivrn
{

class video_encoder_pyrowave : public video_encoder
{
	vk_bundle & vk;
	vk::raii::CommandPool cmd_pool;

	uint8_t bit_depth;
	uint16_t fovea_raw_size = 256;
	uint16_t fovea_feather = 16;
	bool fovea_debug_box = false;
	pyrowave_device pw_device = nullptr;
	pyrowave_encoder pw_encoder = nullptr;

	struct in_t
	{
		vk::raii::Fence fence = nullptr;
		vk::raii::CommandBuffer cmd = nullptr;
		buffer_allocation buffer;
	};
	std::array<in_t, num_slots> in;

	// Scratch buffers for monochrome alpha chroma (8-bit) and P010 -> YUV420P10 unpack (10-bit)
	std::vector<uint8_t> neutral_cbcr_8;
	std::vector<uint16_t> plane_y_10;
	std::vector<uint16_t> plane_cb_10;
	std::vector<uint16_t> plane_cr_10;

	// Reusable packetization scratch
	std::vector<pyrowave_packet> packets;
	std::vector<uint8_t> raw_bitstream;

public:
	video_encoder_pyrowave(wivrn::vk_bundle & vk, const encoder_settings & settings, uint8_t stream_idx);
	~video_encoder_pyrowave() override;

	void present_image(vk::Image y_cbcr, vk::SemaphoreSubmitInfo info, uint8_t slot, uint64_t frame_index) override;

	std::optional<data> encode(uint8_t slot, uint64_t frame_id) override;
};

} // namespace wivrn

#endif // WIVRN_USE_PYROWAVE
