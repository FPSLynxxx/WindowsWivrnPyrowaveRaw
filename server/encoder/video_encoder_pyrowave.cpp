/*
 * WiVRn VR streaming — PyroWave VR ultra-low-latency Vulkan wavelet encoder
 * Integrates webhead2oo9/pyrowave-vr (MIT) into WiVRn (GPLv3).
 */

#include "video_encoder_pyrowave.h"

#if WIVRN_USE_PYROWAVE

#include "encoder/encoder_settings.h"
#include "util/u_logging.h"
#include "utils/wivrn_vk_bundle.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <stdexcept>

namespace
{

constexpr uint32_t PYROWAVE_FRAME_MAGIC = 0x57525950u;    // "PYRW" (v2)
constexpr uint32_t PYROWAVE_FRAME_MAGIC_V3 = 0x58525950u; // "PYRX" (v3 with auto-sync width/height)
constexpr uint16_t PYROWAVE_FLAG_TENBIT = 1u;
constexpr uint16_t PYROWAVE_FLAG_FOVEA_DEBUG_BOX = 4u;
constexpr size_t PYROWAVE_PACKET_BOUNDARY = 1200;

class pyrowave_idr_handler : public wivrn::idr_handler
{
public:
	void on_feedback(const wivrn::from_headset::feedback &) override {}
	void reset() override {}
	bool should_skip(uint64_t, uint8_t) override { return false; }
};

vk::raii::CommandPool make_cmd_pool(wivrn::vk_bundle & vk, uint8_t stream_idx)
{
	auto res = vk.device.createCommandPool(vk::CommandPoolCreateInfo{
	        .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer | vk::CommandPoolCreateFlagBits::eTransient,
	        .queueFamilyIndex = vk.transfer_queue ? vk.transfer_queue.family_index : vk.queue.family_index,
	});
	vk.name(res, std::format("pyrowave encoder {} command pool", stream_idx));
	return res;
}

pyrowave_device create_matching_pyrowave_device(vk::raii::PhysicalDevice & physical_device)
{
	auto props2 = physical_device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
	const auto & props = props2.get<vk::PhysicalDeviceProperties2>().properties;
	const auto & id_props = props2.get<vk::PhysicalDeviceIDProperties>();

	pyrowave_uuid dev_uuid{};
	pyrowave_uuid drv_uuid{};
	std::memcpy(dev_uuid.uuid, id_props.deviceUUID.data(), VK_UUID_SIZE);
	std::memcpy(drv_uuid.uuid, id_props.driverUUID.data(), VK_UUID_SIZE);

	pyrowave_device dev = nullptr;
	if (pyrowave_create_device_by_compat(
	            props.vendorID,
	            props.deviceID,
	            &dev_uuid,
	            &drv_uuid,
	            nullptr,
	            VK_QUEUE_GLOBAL_PRIORITY_MEDIUM,
	            &dev) == PYROWAVE_SUCCESS &&
	    dev != nullptr)
	{
		return dev;
	}

	if (pyrowave_create_default_device(&dev) != PYROWAVE_SUCCESS || dev == nullptr)
		throw std::runtime_error("Failed to initialize PyroWave Vulkan compute device");
	return dev;
}

} // namespace

wivrn::video_encoder_pyrowave::video_encoder_pyrowave(
        wivrn::vk_bundle & vk,
        const encoder_settings & settings,
        uint8_t stream_idx) :
        video_encoder(vk,
                      stream_idx,
                      vk.transfer_queue ? vk.transfer_queue.family_index : vk.queue.family_index,
                      settings,
                      std::make_unique<pyrowave_idr_handler>(),
                      true),
        vk{vk},
        cmd_pool{make_cmd_pool(vk, stream_idx)},
        bit_depth{settings.bit_depth}
{
	if (bit_depth != 8 && bit_depth != 10)
		throw std::runtime_error("PyroWave encoder supports 8-bit and 10-bit only");

	if ((extent.width % 2) != 0 || (extent.height % 2) != 0)
		throw std::runtime_error("PyroWave 4:2:0 encoder requires even dimensions");

	pw_device = create_matching_pyrowave_device(vk.physical_device);

	pyrowave_encoder_create_info enc_info{};
	enc_info.device = pw_device;
	enc_info.width = static_cast<int>(extent.width);
	enc_info.height = static_cast<int>(extent.height);
	enc_info.chroma = PYROWAVE_CHROMA_SUBSAMPLING_420;

	if (pyrowave_encoder_create(&enc_info, &pw_encoder) != PYROWAVE_SUCCESS || !pw_encoder)
	{
		pyrowave_device_destroy(pw_device);
		pw_device = nullptr;
		throw std::runtime_error("Failed to create PyroWave encoder");
	}

	// Apply pyrowave-vr angular-density CSF tuning (overridable via WiVRn encoder options)
	float cpd_nyquist = 22.0f;
	float chroma_cpd_scale = 1.25f;
	if (auto it = settings.options.find("cpd_nyquist"); it != settings.options.end())
	{
		try { cpd_nyquist = std::stof(it->second); } catch (...) {}
	}
	if (auto it = settings.options.find("chroma_cpd_scale"); it != settings.options.end())
	{
		try { chroma_cpd_scale = std::stof(it->second); } catch (...) {}
	}
	if (auto it = settings.options.find("fovea_raw_size"); it != settings.options.end())
	{
		try { fovea_raw_size = static_cast<uint16_t>(std::clamp(std::stoi(it->second), 0, 1024)); } catch (...) {}
	}
	if (auto it = settings.options.find("fovea_feather"); it != settings.options.end())
	{
		try { fovea_feather = static_cast<uint16_t>(std::clamp(std::stoi(it->second), 0, 64)); } catch (...) {}
	}
	if (auto it = settings.options.find("fovea_debug_box"); it != settings.options.end())
	{
		fovea_debug_box = (it->second == "1" || it->second == "true" || it->second == "True");
	}
	// Alpha stream (stream_idx >= 2) stays pure PyroWave; color eye streams carry raw fovea patch
	if (stream_idx >= 2)
		fovea_raw_size = 0;
	fovea_raw_size &= ~uint16_t(1);
	pyrowave_encoder_set_csf_params(pw_encoder, cpd_nyquist, chroma_cpd_scale);

	const vk::DeviceSize bytes_per_sample = (bit_depth == 10) ? 2 : 1;
	vk::DeviceSize buffer_size = vk::DeviceSize(extent.width) * extent.height * bytes_per_sample;
	if (stream_idx < 2)
		buffer_size += buffer_size / 2;

	if (bit_depth == 8 && stream_idx >= 2)
	{
		neutral_cbcr_8.assign((size_t(extent.width) * extent.height) / 2, 0x80u);
	}
	else if (bit_depth == 10)
	{
		plane_y_10.resize(size_t(extent.width) * extent.height);
		plane_cb_10.assign((size_t(extent.width) * extent.height) / 4, 512u);
		plane_cr_10.assign((size_t(extent.width) * extent.height) / 4, 512u);
	}

	auto command_buffers = vk.device.allocateCommandBuffers(
	        {.commandPool = *cmd_pool,
	         .commandBufferCount = num_slots});

	for (size_t i = 0; i < num_slots; ++i)
	{
		in[i].cmd = std::move(command_buffers[i]);
		in[i].buffer = buffer_allocation(
		        vk.device,
		        {
		                .size = buffer_size,
		                .usage = vk::BufferUsageFlagBits::eTransferDst,
		        },
		        {
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
		        },
		        "pyrowave encoder staging buffer");
		in[i].fence = vk::raii::Fence(
		        vk.device,
		        vk::FenceCreateInfo{.flags = vk::FenceCreateFlagBits::eSignaled});
	}

	U_LOG_I("PyroWave VR encoder initialized for stream %u (%ux%u, %u-bit, cpd=%.1f, chroma=%.2f, raw_fovea=%ux%u, feather=%u)",
	        stream_idx, extent.width, extent.height, bit_depth, cpd_nyquist, chroma_cpd_scale, fovea_raw_size, fovea_raw_size, fovea_feather);
}

wivrn::video_encoder_pyrowave::~video_encoder_pyrowave()
{
	if (pw_encoder)
	{
		pyrowave_encoder_destroy(pw_encoder);
		pw_encoder = nullptr;
	}
	if (pw_device)
	{
		pyrowave_device_destroy(pw_device);
		pw_device = nullptr;
	}
}

void wivrn::video_encoder_pyrowave::present_image(
        vk::Image y_cbcr,
        vk::SemaphoreSubmitInfo compositor_sem,
        uint8_t slot,
        uint64_t)
{
	if (vk.device.waitForFences(*in[slot].fence, true, 1'000'000'000) == vk::Result::eTimeout)
	{
		U_LOG_E("PyroWave encoder timeout waiting for fence on stream %u", stream_idx);
		return;
	}

	auto & cmd = in[slot].cmd;
	cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

	if (need_transfer)
	{
		vk::ImageMemoryBarrier2 barrier{
		        .dstStageMask = vk::PipelineStageFlagBits2KHR::eTransfer,
		        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
		        .srcQueueFamilyIndex = vk.queue.family_index,
		        .dstQueueFamilyIndex = target_queue,
		        .image = y_cbcr,
		        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
		                             .baseMipLevel = 0,
		                             .levelCount = 1,
		                             .baseArrayLayer = stream_idx,
		                             .layerCount = 1},
		};
		cmd.pipelineBarrier2({
		        .imageMemoryBarrierCount = 1,
		        .pImageMemoryBarriers = &barrier,
		});
	}

	const vk::DeviceSize bytes_per_sample = (bit_depth == 10) ? 2 : 1;
	const vk::DeviceSize y_bytes = vk::DeviceSize(extent.width) * extent.height * bytes_per_sample;
	std::array regions{
	        vk::BufferImageCopy{
	                .imageSubresource = {
	                        .aspectMask = vk::ImageAspectFlagBits::ePlane0,
	                        .baseArrayLayer = stream_idx,
	                        .layerCount = 1,
	                },
	                .imageExtent = {
	                        .width = extent.width,
	                        .height = extent.height,
	                        .depth = 1,
	                },
	        },
	        vk::BufferImageCopy{
	                .bufferOffset = y_bytes,
	                .imageSubresource = {
	                        .aspectMask = vk::ImageAspectFlagBits::ePlane1,
	                        .baseArrayLayer = stream_idx,
	                        .layerCount = 1,
	                },
	                .imageExtent = {
	                        .width = extent.width / 2,
	                        .height = extent.height / 2,
	                        .depth = 1,
	                },
	        },
	};
	cmd.copyImageToBuffer(
	        y_cbcr,
	        vk::ImageLayout::eGeneral,
	        in[slot].buffer,
	        std::span(regions.data(), stream_idx < 2 ? 2 : 1));

	cmd.end();

	std::unique_lock lock(vk.transfer_queue ? vk.transfer_queue.mutex : vk.queue.mutex);
	vk::CommandBufferSubmitInfo cmd_info{
	        .commandBuffer = *cmd,
	};
	compositor_sem.stageMask = vk::PipelineStageFlagBits2::eTransfer;

	vk.device.resetFences(*in[slot].fence);
	(vk.transfer_queue ? vk.transfer_queue : vk.queue)
	        .queue.submit2(vk::SubmitInfo2{
	                               .waitSemaphoreInfoCount = 1,
	                               .pWaitSemaphoreInfos = &compositor_sem,
	                               .commandBufferInfoCount = 1,
	                               .pCommandBufferInfos = &cmd_info,
	                       },
	                       *in[slot].fence);
}

std::optional<wivrn::video_encoder::data> wivrn::video_encoder_pyrowave::encode(uint8_t slot, uint64_t)
{
	if (vk.device.waitForFences(*in[slot].fence, true, 1'000'000'000) == vk::Result::eTimeout)
	{
		U_LOG_W("PyroWave encoder timeout on stream %u", stream_idx);
		return {};
	}

	uint8_t * mapped = static_cast<uint8_t *>(in[slot].buffer.map());

	// Compute exact eye-tracked (or fixed) fovea patch rect in encoded image pixels BEFORE wavelet encode
	// so we can extract untouched RAW fovea bytes and flatten the overwritten inner core to reclaim bits
	// for the parafoveal ring right outside the fovea box.
	uint16_t fx = 0, fy = 0, fw = 0, fh = 0;
	if (fovea_raw_size > 0 && stream_idx < 2)
	{
		auto axis_center = [](const std::vector<uint16_t> & buckets, uint32_t dim) -> uint32_t {
			if (buckets.empty())
				return dim / 2;
			const size_t mid = buckets.size() / 2;
			uint32_t start = 0;
			for (size_t i = 0; i < mid; ++i)
				start += buckets[i];
			return std::min(dim, start + uint32_t(buckets[mid]) / 2);
		};
		const auto & fov = current_view_info().foveation[stream_idx];
		const uint32_t cx = axis_center(fov.x, extent.width);
		const uint32_t cy = axis_center(fov.y, extent.height);

		fw = static_cast<uint16_t>(std::min<uint32_t>(fovea_raw_size, extent.width) & ~1u);
		fh = static_cast<uint16_t>(std::min<uint32_t>(fovea_raw_size, extent.height) & ~1u);
		const int32_t x0 = std::clamp<int32_t>(int32_t(cx) - int32_t(fw) / 2, 0, int32_t(extent.width) - int32_t(fw));
		const int32_t y0 = std::clamp<int32_t>(int32_t(cy) - int32_t(fh) / 2, 0, int32_t(extent.height) - int32_t(fh));
		fx = static_cast<uint16_t>(x0 & ~1);
		fy = static_cast<uint16_t>(y0 & ~1);
	}

	const uint16_t feather = (fw > 0 && fh > 0) ? std::min<uint16_t>(fovea_feather, std::min(fw, fh) / 4) : 0;
	const size_t bps_sample = (bit_depth == 10) ? 2 : 1;
	const size_t fovea_y_bytes = size_t(fw) * fh * bps_sample;
	const size_t fovea_uv_bytes = (size_t(fw) * fh / 2) * bps_sample;
	const size_t fovea_payload_bytes = (fw > 0 && fh > 0) ? (fovea_y_bytes + fovea_uv_bytes) : 0;

	std::vector<uint8_t> fovea_copy(fovea_payload_bytes);
	if (fw > 0 && fh > 0)
	{
		// Extract untouched RAW fovea patch first
		uint8_t * fdst = fovea_copy.data();
		const size_t y_stride = size_t(extent.width) * bps_sample;
		const size_t row_bytes = size_t(fw) * bps_sample;
		for (uint16_t row = 0; row < fh; ++row)
		{
			const uint8_t * src_row = mapped + size_t(fy + row) * y_stride + size_t(fx) * bps_sample;
			std::memcpy(fdst, src_row, row_bytes);
			fdst += row_bytes;
		}
		const uint8_t * uv_base = mapped + size_t(extent.width) * extent.height * bps_sample;
		const uint16_t uv_h = fh / 2;
		const uint16_t uv_y0 = fy / 2;
		for (uint16_t row = 0; row < uv_h; ++row)
		{
			const uint8_t * src_row = uv_base + size_t(uv_y0 + row) * y_stride + size_t(fx) * bps_sample;
			std::memcpy(fdst, src_row, row_bytes);
			fdst += row_bytes;
		}

		// Flatten strictly overwritten inner core in staging buffer (8-bit NV12) so PyroWave
		// spends ~0 bits on pixels that will be replaced 100% by RAW fovea
		const uint16_t margin = static_cast<uint16_t>(std::min<uint32_t>(feather + 12u, std::min(fw, fh) / 2));
		if (bit_depth == 8 && margin * 2 + 16 < fw && margin * 2 + 16 < fh)
		{
			const uint16_t ix0 = static_cast<uint16_t>((fx + margin) & ~1u);
			const uint16_t iy0 = static_cast<uint16_t>((fy + margin) & ~1u);
			const uint16_t iw = static_cast<uint16_t>((fw - margin * 2) & ~1u);
			const uint16_t ih = static_cast<uint16_t>((fh - margin * 2) & ~1u);
			const uint8_t dc_y = mapped[size_t(fy + fh / 2) * extent.width + (fx + fw / 2)];
			uint8_t * uv_mut = mapped + size_t(extent.width) * extent.height;
			const uint8_t dc_cb = uv_mut[size_t((fy + fh / 2) / 2) * extent.width + ((fx + fw / 2) & ~1u)];
			const uint8_t dc_cr = uv_mut[size_t((fy + fh / 2) / 2) * extent.width + ((fx + fw / 2) & ~1u) + 1];
			for (uint16_t r = 0; r < ih; ++r)
				std::memset(mapped + size_t(iy0 + r) * extent.width + ix0, dc_y, iw);
			for (uint16_t r = 0; r < ih / 2; ++r)
			{
				uint8_t * uvr = uv_mut + size_t(iy0 / 2 + r) * extent.width + ix0;
				for (uint16_t c = 0; c < iw; c += 2)
				{
					uvr[c] = dc_cb;
					uvr[c + 1] = dc_cr;
				}
			}
		}
	}

	pyrowave_cpu_buffer cpu_buf{};
	cpu_buf.width = static_cast<int>(extent.width);
	cpu_buf.height = static_cast<int>(extent.height);

	if (bit_depth == 8)
	{
		const size_t y_size = size_t(extent.width) * extent.height;
		cpu_buf.format = PYROWAVE_CPU_BUFFER_FORMAT_NV12;
		cpu_buf.data[0] = mapped;
		cpu_buf.row_stride_in_bytes[0] = extent.width;
		cpu_buf.plane_size_in_bytes[0] = y_size;
		cpu_buf.data[1] = (stream_idx < 2) ? (mapped + y_size) : neutral_cbcr_8.data();
		cpu_buf.row_stride_in_bytes[1] = extent.width;
		cpu_buf.plane_size_in_bytes[1] = y_size / 2;
	}
	else
	{
		// Unpack P010 (10 MSBs in uint16, interleaved CbCr) -> YUV420P10 (10 LSBs in uint16, planar)
		const size_t y_count = size_t(extent.width) * extent.height;
		const size_t c_count = y_count / 4;
		const auto * src_y = reinterpret_cast<const uint16_t *>(mapped);
		for (size_t i = 0; i < y_count; ++i)
			plane_y_10[i] = src_y[i] >> 6;

		if (stream_idx < 2)
		{
			const auto * src_cbcr = src_y + y_count;
			for (size_t i = 0; i < c_count; ++i)
			{
				plane_cb_10[i] = src_cbcr[2 * i] >> 6;
				plane_cr_10[i] = src_cbcr[2 * i + 1] >> 6;
			}
		}

		cpu_buf.format = PYROWAVE_CPU_BUFFER_FORMAT_YUV420P10;
		cpu_buf.data[0] = plane_y_10.data();
		cpu_buf.row_stride_in_bytes[0] = size_t(extent.width) * 2;
		cpu_buf.plane_size_in_bytes[0] = y_count * 2;
		cpu_buf.data[1] = plane_cb_10.data();
		cpu_buf.row_stride_in_bytes[1] = size_t(extent.width / 2) * 2;
		cpu_buf.plane_size_in_bytes[1] = c_count * 2;
		cpu_buf.data[2] = plane_cr_10.data();
		cpu_buf.row_stride_in_bytes[2] = size_t(extent.width / 2) * 2;
		cpu_buf.plane_size_in_bytes[2] = c_count * 2;
	}

	const float fps = std::max(pending_framerate.load(), 30.0f);
	const double bps = std::max<double>(pending_bitrate.load(), 10'000'000.0);
	const size_t target_bytes = std::clamp<size_t>(
	        static_cast<size_t>((bps / fps) / 8.0),
	        16'384,
	        2'097'152);

	pyrowave_rate_control rc{};
	rc.maximum_bitstream_size = target_bytes;

	pyrowave_result enc_res = pyrowave_encoder_encode_cpu(pw_encoder, &cpu_buf, &rc);
	if (enc_res != PYROWAVE_SUCCESS)
	{
		U_LOG_E("pyrowave_encoder_encode_cpu failed (%d) on stream %u", int(enc_res), stream_idx);
		return {};
	}

	size_t num_packets = 0;
	if (pyrowave_encoder_compute_num_packets(pw_encoder, PYROWAVE_PACKET_BOUNDARY, &num_packets) != PYROWAVE_SUCCESS ||
	    num_packets == 0)
	{
		U_LOG_W("pyrowave_encoder_compute_num_packets failed or returned 0 on stream %u", stream_idx);
		return {};
	}

	packets.resize(num_packets);
	raw_bitstream.resize(std::max(target_bytes + num_packets * 64, size_t(65'536)));

	size_t out_packets = num_packets;
	if (pyrowave_encoder_packetize(
	            pw_encoder,
	            packets.data(),
	            PYROWAVE_PACKET_BOUNDARY,
	            &out_packets,
	            raw_bitstream.data(),
	            raw_bitstream.size()) != PYROWAVE_SUCCESS ||
	    out_packets == 0)
	{
		U_LOG_E("pyrowave_encoder_packetize failed on stream %u", stream_idx);
		return {};
	}

	// Frame format (PYRX v3):
	// [u32 magic][u16 width][u16 height][u32 packet_count]
	//   [u16 pkt_size][pkt_bytes...] * packet_count
	// [u16 fx][u16 fy][u16 fw][u16 fh][u16 feather][u16 flags]
	//   [raw Y patch][raw interleaved CbCr patch] (when fw > 0 && fh > 0)
	size_t total_wire = sizeof(uint32_t) + sizeof(uint16_t) * 2 + sizeof(uint32_t) + sizeof(uint16_t) * 6 + fovea_payload_bytes;
	for (size_t i = 0; i < out_packets; ++i)
		total_wire += sizeof(uint16_t) + packets[i].size;

	auto framed = std::make_shared<std::vector<uint8_t>>(total_wire);
	uint8_t * dst = framed->data();
	uint32_t magic = PYROWAVE_FRAME_MAGIC_V3;
	uint16_t hdr_w = static_cast<uint16_t>(extent.width);
	uint16_t hdr_h = static_cast<uint16_t>(extent.height);
	uint32_t count = static_cast<uint32_t>(out_packets);
	std::memcpy(dst, &magic, sizeof(magic));
	dst += sizeof(magic);
	std::memcpy(dst, &hdr_w, sizeof(hdr_w));
	dst += sizeof(hdr_w);
	std::memcpy(dst, &hdr_h, sizeof(hdr_h));
	dst += sizeof(hdr_h);
	std::memcpy(dst, &count, sizeof(count));
	dst += sizeof(count);

	for (size_t i = 0; i < out_packets; ++i)
	{
		uint16_t psz = static_cast<uint16_t>(packets[i].size);
		std::memcpy(dst, &psz, sizeof(psz));
		dst += sizeof(psz);
		std::memcpy(dst, raw_bitstream.data() + packets[i].offset, packets[i].size);
		dst += packets[i].size;
	}

	uint16_t flags = (bit_depth == 10) ? PYROWAVE_FLAG_TENBIT : 0u;
	if (fovea_debug_box)
		flags |= PYROWAVE_FLAG_FOVEA_DEBUG_BOX;
	const uint16_t fhdr[6] = {fx, fy, fw, fh, feather, flags};
	std::memcpy(dst, fhdr, sizeof(fhdr));
	dst += sizeof(fhdr);

	if (fovea_payload_bytes > 0)
	{
		std::memcpy(dst, fovea_copy.data(), fovea_payload_bytes);
		dst += fovea_payload_bytes;
	}

	return wivrn::video_encoder::data{
	        .encoder = this,
	        .span = std::span<uint8_t>(framed->data(), framed->size()),
	        .mem = std::move(framed),
	};
}

#endif // WIVRN_USE_PYROWAVE
