/*
 * WiVRn VR streaming — PyroWave VR ultra-low-latency Vulkan wavelet decoder
 * Integrates webhead2oo9/pyrowave-vr (MIT) into WiVRn (GPLv3).
 */

#include "pyrowave_decoder.h"

#if WIVRN_USE_PYROWAVE

#include "application.h"
#include "scenes/stream.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <stdexcept>

namespace
{

constexpr uint32_t PYROWAVE_FRAME_MAGIC = 0x57525950u;    // "PYRW" (v2)
constexpr uint32_t PYROWAVE_FRAME_MAGIC_V3 = 0x58525950u; // "PYRX" (v3 with auto-sync width/height)
constexpr uint16_t PYROWAVE_FLAG_FOVEA_RGB444 = 2u;
constexpr uint16_t PYROWAVE_FLAG_FOVEA_DEBUG_BOX = 4u;
constexpr uint16_t PYROWAVE_FLAG_FOVEA_WARP = 16u;

std::mutex g_pw_stats_mtx;
wivrn::pyrowave_decoder::live_stats g_pw_stats{};
std::chrono::steady_clock::time_point g_pw_last_frame_tp{};

inline float warp_axis_1d(float u, float c, float k)
{
	const float d = u - c;
	const float ad = std::abs(d);
	const float max_d = (d >= 0.0f) ? std::max(1.0f - c, 1e-4f) : std::max(c, 1e-4f);
	const float t = std::min(ad / max_d, 1.0f);
	// Forward warp maps display coord -> encoded coord (matches Windows encoder inverse warp)
	const float w = (t * (1.0f + k * (1.0f - t))) / (1.0f + k * 0.0f);
	// Exact inverse of Windows forward warp: encoded u_enc = c + sign(d) * max_d * (t / (1 + k*(1-t)) * (1+k))?
	// Windows encoder maps output pixel u_enc -> input pixel u_src via:
	//   u_src = c + sign(d) * max_d * (t * (1 + k*t) / (1 + k))
	// Therefore, to unwarp on decode (find u_enc for a given display pixel u_src):
	//   Solve t_enc * (1 + k * t_enc) / (1 + k) = t_src  =>  k*t^2 + t - t_src*(1+k) = 0
	const float t_enc = (-1.0f + std::sqrt(1.0f + 4.0f * k * t * (1.0f + k))) / (2.0f * k);
	(void)w;
	return std::clamp(c + (d >= 0.0f ? 1.0f : -1.0f) * max_d * t_enc, 0.0f, 1.0f);
}

struct pyrowave_blit_handle : public wivrn::decoder::blit_handle
{
	std::atomic_bool & free;

	pyrowave_blit_handle(
	        const wivrn::from_headset::feedback & feedback,
	        const wivrn::to_headset::video_stream_data_shard::view_info_t & view_info,
	        vk::ImageView image_view,
	        vk::Image image,
	        vk::Extent2D extent,
	        vk::ImageLayout & current_layout,
	        vk::Semaphore semaphore,
	        uint64_t & semaphore_val,
	        std::atomic_bool & free) :
	        wivrn::decoder::blit_handle{feedback, view_info, image_view, image, extent, current_layout, semaphore, &semaphore_val},
	        free(free) {}

	~pyrowave_blit_handle()
	{
		free = true;
	}
};

vk::raii::Sampler make_sampler(
        vk::raii::Device & device,
        vk::SamplerYcbcrConversion ycbcr_conversion)
{
	vk::StructureChain info{
	        vk::SamplerCreateInfo{
	                .magFilter = vk::Filter::eLinear,
	                .minFilter = vk::Filter::eLinear,
	                .mipmapMode = vk::SamplerMipmapMode::eNearest,
	                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
	                .maxAnisotropy = 1,
	        },
	        vk::SamplerYcbcrConversionInfo{
	                .conversion = ycbcr_conversion,
	        },
	};
	if (ycbcr_conversion == VK_NULL_HANDLE)
		info.unlink<vk::SamplerYcbcrConversionInfo>();
	return vk::raii::Sampler(device, info.get());
}

vk::Format pick_vk_format(uint8_t stream_index, uint8_t bit_depth)
{
	if (stream_index == 2)
		return (bit_depth == 10) ? vk::Format::eR16Unorm : vk::Format::eR8Unorm;
	return (bit_depth == 10) ? vk::Format::eG10X6B10X6R10X62Plane420Unorm3Pack16
	                         : vk::Format::eG8B8R82Plane420Unorm;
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
		throw std::runtime_error("Failed to initialize PyroWave client Vulkan device");
	return dev;
}

} // namespace

namespace wivrn
{

pyrowave_decoder::pyrowave_decoder(
        vk::raii::Device & device,
        vk::raii::PhysicalDevice & physical_device,
        uint32_t vk_queue_family_index,
        const wivrn::to_headset::video_stream_description & description,
        uint8_t stream_index,
        std::weak_ptr<scenes::stream> scene,
        shard_accumulator * accumulator) :
        device(device),
        bit_depth(8),
        ycbcr_conversion(stream_index == 2
                                 ? nullptr
                                 : vk::raii::SamplerYcbcrConversion(
                                           device,
                                           {
                                                   .format = pick_vk_format(stream_index, bit_depth),
                                                   .ycbcrModel = vk::SamplerYcbcrModelConversion::eYcbcr709,
                                                   .ycbcrRange = vk::SamplerYcbcrRange::eItuFull,
                                                   .chromaFilter = vk::Filter::eLinear,
                                           })),
        sampler_(make_sampler(device, *ycbcr_conversion)),
        command_pool(device, vk::CommandPoolCreateInfo{
                                     .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                                     .queueFamilyIndex = vk_queue_family_index,
                             }),
        cmd(device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
                .commandPool = *command_pool,
                .commandBufferCount = 1,
        })[0]
                    .release()),
        fence(device, vk::FenceCreateInfo{.flags = vk::FenceCreateFlagBits::eSignaled}),
        stream_index(stream_index),
        extent{
                .width = description.width,
                .height = description.height / (stream_index == 2 ? 2u : 1u),
        },
        weak_scene(scene),
        accumulator(accumulator)
{
	pw_device = create_matching_pyrowave_device(physical_device);

	// Automatically pick fragment iDWT path on mobile GPUs (e.g. Steam Frame Adreno 750) when preferred
	// Note: 10-bit scaling requires compute path per pyrowave.h
	const bool use_fragment = (bit_depth == 8) && pyrowave_decoder_device_prefers_fragment_path(pw_device);

	pyrowave_decoder_create_info dec_info{};
	dec_info.device = pw_device;
	dec_info.width = static_cast<int>(extent.width);
	dec_info.height = static_cast<int>(extent.height);
	dec_info.chroma = PYROWAVE_CHROMA_SUBSAMPLING_420;
	dec_info.fragment_path = use_fragment;

	if (pyrowave_decoder_create(&dec_info, &pw_decoder) != PYROWAVE_SUCCESS || !pw_decoder)
	{
		pyrowave_device_destroy(pw_device);
		pw_device = nullptr;
		throw std::runtime_error("Failed to create PyroWave decoder");
	}

	const vk::DeviceSize bytes_per_sample = (bit_depth == 10) ? 2 : 1;
	vk::DeviceSize buffer_size = vk::DeviceSize(extent.width) * extent.height * bytes_per_sample;
	if (stream_index < 2)
		buffer_size += buffer_size / 2;

	const vk::Format format = pick_vk_format(stream_index, bit_depth);
	for (auto & s: staging)
	{
		s = buffer_allocation(
		        device,
		        {
		                .size = buffer_size,
		                .usage = vk::BufferUsageFlagBits::eTransferSrc,
		        },
		        {
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO,
		        },
		        "pyrowave decode staging buffer");
	}

	const size_t y_count = size_t(extent.width) * extent.height;
	const size_t c_count = y_count / 4;
	if (bit_depth == 8)
	{
		scratch_cb_8.resize(c_count);
		scratch_cr_8.resize(c_count);
	}
	else
	{
		scratch_y_10.resize(y_count);
		scratch_cb_10.resize(c_count);
		scratch_cr_10.resize(c_count);
	}

	for (auto & item: image_pool)
	{
		item.image = image_allocation(
		        device,
		        vk::ImageCreateInfo{
		                .imageType = vk::ImageType::e2D,
		                .format = format,
		                .extent = {
		                        .width = extent.width,
		                        .height = extent.height,
		                        .depth = 1,
		                },
		                .mipLevels = 1,
		                .arrayLayers = 1,
		                .tiling = vk::ImageTiling::eOptimal,
		                .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
		        },
		        {
		                .usage = VMA_MEMORY_USAGE_AUTO,
		        },
		        "pyrowave decoded image");

		vk::SamplerYcbcrConversionInfo conv{
		        .conversion = *ycbcr_conversion,
		};
		vk::ImageViewCreateInfo view_info{
		        .pNext = (stream_index < 2) ? &conv : nullptr,
		        .image = item.image,
		        .viewType = vk::ImageViewType::e2D,
		        .format = format,
		        .subresourceRange = {
		                .aspectMask = vk::ImageAspectFlagBits::eColor,
		                .levelCount = 1,
		                .layerCount = 1,
		        },
		};
		item.view_full = vk::raii::ImageView(device, view_info);

		item.semaphore = vk::raii::Semaphore(
		        device,
		        vk::StructureChain{
		                vk::SemaphoreCreateInfo{},
		                vk::SemaphoreTypeCreateInfo{
		                        .semaphoreType = vk::SemaphoreType::eTimeline,
		                },
		        }
		                .get());
	}

	spdlog::info("PyroWave VR decoder initialized for stream {} ({}x{}, {}-bit, fragment_path={}, async_worker=true, gpu_unwarp=true)",
	             stream_index, extent.width, extent.height, bit_depth, use_fragment);
	decode_thread = std::thread(&pyrowave_decoder::decode_worker_loop, this);
}

pyrowave_decoder::~pyrowave_decoder()
{
	{
		std::lock_guard<std::mutex> lk(queue_mtx);
		stop_thread = true;
		pending.reset();
	}
	queue_cv.notify_all();
	if (decode_thread.joinable())
		decode_thread.join();

	(void)device.waitForFences(*fence, true, 1'000'000'000);

	if (pw_decoder)
	{
		pyrowave_decoder_destroy(pw_decoder);
		pw_decoder = nullptr;
	}
	if (pw_device)
	{
		pyrowave_device_destroy(pw_device);
		pw_device = nullptr;
	}
}

void pyrowave_decoder::push_data(std::span<std::span<const uint8_t>> data, uint64_t frame_index, bool)
{
	if (frame_index != current_frame)
	{
		frame_bytes.clear();
		current_frame = frame_index;
	}
	for (const auto & chunk: data)
	{
		frame_bytes.insert(frame_bytes.end(), chunk.begin(), chunk.end());
	}
}

void pyrowave_decoder::frame_completed(
        const from_headset::feedback & feedback,
        const to_headset::video_stream_data_shard::view_info_t & view_info)
{
	if (frame_bytes.size() < sizeof(uint32_t) * 2)
	{
		frame_bytes.clear();
		return;
	}

	bool dropped_prev = false;
	{
		std::lock_guard<std::mutex> lk(queue_mtx);
		if (pending.has_value())
			dropped_prev = true;
		pending.emplace(pending_frame{
		        .bytes = std::move(frame_bytes),
		        .feedback = feedback,
		        .view_info = view_info,
		});
		frame_bytes.clear();
	}
	if (dropped_prev)
	{
		std::lock_guard<std::mutex> lk(g_pw_stats_mtx);
		g_pw_stats.frames_dropped++;
	}
	queue_cv.notify_one();
}

void pyrowave_decoder::decode_worker_loop()
{
	while (true)
	{
		pending_frame job;
		{
			std::unique_lock<std::mutex> lk(queue_mtx);
			queue_cv.wait(lk, [&] { return stop_thread || pending.has_value(); });
			if (stop_thread)
				return;
			job = std::move(*pending);
			pending.reset();
		}
		decode_and_submit(std::move(job));
	}
}

void pyrowave_decoder::decode_and_submit(pending_frame && job)
{
	auto & bytes = job.bytes;
	const size_t total_frame_bytes = bytes.size();
	if (total_frame_bytes < sizeof(uint32_t) * 2)
		return;

	uint32_t magic = 0;
	uint32_t pkt_count = 0;
	size_t offset = 0;
	std::memcpy(&magic, bytes.data(), sizeof(magic));
	offset += sizeof(magic);
	if (magic == PYROWAVE_FRAME_MAGIC_V3)
	{
		if (bytes.size() < sizeof(uint32_t) * 2 + sizeof(uint16_t) * 2)
			return;
		offset += sizeof(uint16_t) * 2; // u16 width, u16 height
		std::memcpy(&pkt_count, bytes.data() + offset, sizeof(pkt_count));
		offset += sizeof(pkt_count);
	}
	else if (magic == PYROWAVE_FRAME_MAGIC)
	{
		std::memcpy(&pkt_count, bytes.data() + offset, sizeof(pkt_count));
		offset += sizeof(pkt_count);
	}
	else
	{
		spdlog::warn("Invalid PyroWave frame header on stream {}", stream_index);
		return;
	}
	if (pkt_count == 0)
	{
		spdlog::warn("Invalid PyroWave packet count on stream {}", stream_index);
		return;
	}

	pyrowave_decoder_clear(pw_decoder);

	uint32_t pushed = 0;
	for (uint32_t i = 0; i < pkt_count && offset + sizeof(uint16_t) <= bytes.size(); ++i)
	{
		uint16_t psz = 0;
		std::memcpy(&psz, bytes.data() + offset, sizeof(psz));
		offset += sizeof(psz);
		if (offset + psz > bytes.size())
			break;
		if (pyrowave_decoder_push_packet(pw_decoder, bytes.data() + offset, psz) == PYROWAVE_SUCCESS)
			++pushed;
		offset += psz;
	}

	// Parse optional RAW uncompressed fovea patch appended after PyroWave packets
	uint16_t fx = 0, fy = 0, fw = 0, fh = 0, feather = 0, fflags = 0;
	size_t fovea_data_offset = 0;
	size_t raw_fovea_bytes = 0;
	if (offset + sizeof(uint16_t) * 6 <= bytes.size())
	{
		uint16_t fhdr[6]{};
		std::memcpy(fhdr, bytes.data() + offset, sizeof(fhdr));
		offset += sizeof(fhdr);
		const bool is_rgb444 = (fhdr[5] & PYROWAVE_FLAG_FOVEA_RGB444) != 0;
		const size_t bps = (bit_depth == 10) ? 2 : 1;
		const size_t expected_raw = is_rgb444
		                                    ? (size_t(fhdr[2]) * fhdr[3] * 3)
		                                    : ((size_t(fhdr[2]) * fhdr[3] + size_t(fhdr[2]) * fhdr[3] / 2) * bps);
		if (fhdr[2] > 0 && fhdr[3] > 0 &&
		    size_t(fhdr[0]) + fhdr[2] <= extent.width &&
		    size_t(fhdr[1]) + fhdr[3] <= extent.height &&
		    offset + expected_raw <= bytes.size())
		{
			fx = fhdr[0];
			fy = fhdr[1];
			fw = fhdr[2];
			fh = fhdr[3];
			feather = fhdr[4];
			fflags = fhdr[5];
			fovea_data_offset = offset;
			raw_fovea_bytes = expected_raw;
		}
	}

	if (pushed == 0)
	{
		std::lock_guard<std::mutex> lk(g_pw_stats_mtx);
		g_pw_stats.frames_dropped++;
		return;
	}

	auto * item = get_free();
	if (!item)
	{
		{
			std::lock_guard<std::mutex> lk(g_pw_stats_mtx);
			g_pw_stats.frames_dropped++;
		}
		spdlog::warn("No image available in PyroWave pool, discarding frame");
		return;
	}

	const auto t_dec0 = std::chrono::steady_clock::now();

	auto res = device.waitForFences(*fence, true, UINT64_MAX);
	if (res != vk::Result::eSuccess)
		spdlog::warn("PyroWave decoder waitForFences failed");

	uint8_t * dst_mapped = static_cast<uint8_t *>(staging[0].map());
	const size_t y_count = size_t(extent.width) * extent.height;
	const size_t c_count = y_count / 4;

	pyrowave_cpu_buffer cpu_buf{};
	cpu_buf.width = static_cast<int>(extent.width);
	cpu_buf.height = static_cast<int>(extent.height);

	if (bit_depth == 8)
	{
		cpu_buf.format = PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;
		cpu_buf.data[0] = dst_mapped;
		cpu_buf.row_stride_in_bytes[0] = extent.width;
		cpu_buf.plane_size_in_bytes[0] = y_count;
		cpu_buf.data[1] = scratch_cb_8.data();
		cpu_buf.row_stride_in_bytes[1] = extent.width / 2;
		cpu_buf.plane_size_in_bytes[1] = c_count;
		cpu_buf.data[2] = scratch_cr_8.data();
		cpu_buf.row_stride_in_bytes[2] = extent.width / 2;
		cpu_buf.plane_size_in_bytes[2] = c_count;

		if (pyrowave_decoder_decode_cpu_buffer_synchronous(pw_decoder, &cpu_buf) != PYROWAVE_SUCCESS)
		{
			item->free = true;
			spdlog::warn("pyrowave_decoder_decode_cpu_buffer_synchronous (8-bit) failed");
			return;
		}

		if (stream_index < 2)
		{
			// Fast linear chroma interleave; full-frame parafoveal unwarp runs on Adreno GPU in reprojection.glsl!
			uint8_t * dst_cbcr = dst_mapped + y_count;
			for (size_t i = 0; i < c_count; ++i)
			{
				dst_cbcr[2 * i] = scratch_cb_8[i];
				dst_cbcr[2 * i + 1] = scratch_cr_8[i];
			}

			// When warped, pre-unwarp ONLY the small fw*fh fovea patch (~36 KB, <0.05 ms) so the
			// cosine-feathered border blends seamlessly against the GPU-unwarped peripheral outside it.
			if ((fflags & PYROWAVE_FLAG_FOVEA_WARP) != 0 && fw > 0 && fh > 0 && feather > 0)
			{
				const uint32_t W = extent.width;
				const uint32_t H = extent.height;
				const float gc_x = (float(fx) + float(fw) * 0.5f) / float(W);
				const float gc_y = (float(fy) + float(fh) * 0.5f) / float(H);
				constexpr float kWarp = 0.85f;

				std::vector<uint32_t> mx(fw), my(fh);
				for (uint16_t c = 0; c < fw; ++c)
					mx[c] = std::min<uint32_t>(W - 1, static_cast<uint32_t>(warp_axis_1d((float(fx + c) + 0.5f) / float(W), gc_x, kWarp) * float(W)));
				for (uint16_t r = 0; r < fh; ++r)
					my[r] = std::min<uint32_t>(H - 1, static_cast<uint32_t>(warp_axis_1d((float(fy + r) + 0.5f) / float(H), gc_y, kWarp) * float(H)));

				scratch_unwarp_y.resize(size_t(fw) * fh);
				for (uint16_t r = 0; r < fh; ++r)
				{
					const uint8_t * srow = dst_mapped + size_t(my[r]) * W;
					uint8_t * drow = scratch_unwarp_y.data() + size_t(r) * fw;
					for (uint16_t c = 0; c < fw; ++c)
						drow[c] = srow[mx[c]];
				}
				for (uint16_t r = 0; r < fh; ++r)
					std::memcpy(dst_mapped + size_t(fy + r) * W + fx, scratch_unwarp_y.data() + size_t(r) * fw, fw);

				const uint16_t uv_h = fh / 2;
				const uint16_t uv_w = fw / 2;
				const uint16_t uv_y0 = fy / 2;
				const uint32_t CW = W / 2;
				scratch_unwarp_cb.resize(size_t(uv_w) * uv_h * 2);
				for (uint16_t r = 0; r < uv_h; ++r)
				{
					const uint32_t sy = my[r * 2] / 2;
					const uint8_t * scb = scratch_cb_8.data() + size_t(sy) * CW;
					const uint8_t * scr = scratch_cr_8.data() + size_t(sy) * CW;
					uint8_t * drow = scratch_unwarp_cb.data() + size_t(r) * uv_w * 2;
					for (uint16_t c = 0; c < uv_w; ++c)
					{
						const uint32_t sx = mx[c * 2] / 2;
						drow[2 * c + 0] = scb[sx];
						drow[2 * c + 1] = scr[sx];
					}
				}
				for (uint16_t r = 0; r < uv_h; ++r)
					std::memcpy(dst_cbcr + size_t(uv_y0 + r) * W + fx, scratch_unwarp_cb.data() + size_t(r) * uv_w * 2, uv_w * 2);
			}
		}
	}
	else
	{
		cpu_buf.format = PYROWAVE_CPU_BUFFER_FORMAT_YUV420P10;
		cpu_buf.data[0] = scratch_y_10.data();
		cpu_buf.row_stride_in_bytes[0] = size_t(extent.width) * 2;
		cpu_buf.plane_size_in_bytes[0] = y_count * 2;
		cpu_buf.data[1] = scratch_cb_10.data();
		cpu_buf.row_stride_in_bytes[1] = size_t(extent.width / 2) * 2;
		cpu_buf.plane_size_in_bytes[1] = c_count * 2;
		cpu_buf.data[2] = scratch_cr_10.data();
		cpu_buf.row_stride_in_bytes[2] = size_t(extent.width / 2) * 2;
		cpu_buf.plane_size_in_bytes[2] = c_count * 2;

		if (pyrowave_decoder_decode_cpu_buffer_synchronous(pw_decoder, &cpu_buf) != PYROWAVE_SUCCESS)
		{
			item->free = true;
			spdlog::warn("pyrowave_decoder_decode_cpu_buffer_synchronous (10-bit) failed");
			return;
		}

		auto * dst_y = reinterpret_cast<uint16_t *>(dst_mapped);
		for (size_t i = 0; i < y_count; ++i)
			dst_y[i] = static_cast<uint16_t>(scratch_y_10[i] << 6);

		if (stream_index < 2)
		{
			auto * dst_cbcr = dst_y + y_count;
			for (size_t i = 0; i < c_count; ++i)
			{
				dst_cbcr[2 * i] = static_cast<uint16_t>(scratch_cb_10[i] << 6);
				dst_cbcr[2 * i + 1] = static_cast<uint16_t>(scratch_cr_10[i] << 6);
			}
		}
	}

	// Composite lossless RAW fovea patch onto PyroWave peripheral with smooth cosine-feathered border
	if (fw > 0 && fh > 0 && stream_index < 2 && ((fflags & 1u) == (bit_depth == 10 ? 1u : 0u)))
	{
		auto edge_weight = [](uint16_t pos, uint16_t len, uint16_t f) -> float {
			if (f == 0)
				return 1.0f;
			const uint16_t d = std::min<uint16_t>(pos, len - 1 - pos);
			if (d >= f)
				return 1.0f;
			const float t = (float(d) + 0.5f) / float(f);
			return 0.5f - 0.5f * std::cos(t * 3.14159265f);
		};

		const uint8_t * raw_ptr = bytes.data() + fovea_data_offset;
		const bool is_rgb444 = (fflags & PYROWAVE_FLAG_FOVEA_RGB444) != 0;
		if (bit_depth == 8 && is_rgb444)
		{
			// 24-bit RGB 4:4:4 RAW fovea -> BT.709 NV12 composite with cosine feathering
			uint8_t * dst_uv = dst_mapped + y_count;
			for (uint16_t r = 0; r < fh; ++r)
			{
				const float wy = edge_weight(r, fh, feather);
				uint8_t * drow = dst_mapped + size_t(fy + r) * extent.width + fx;
				const uint8_t * srgb = raw_ptr + size_t(r) * fw * 3;
				for (uint16_t c = 0; c < fw; ++c)
				{
					const float R = srgb[c * 3 + 0];
					const float G = srgb[c * 3 + 1];
					const float B = srgb[c * 3 + 2];
					const float Y = std::clamp(0.2126f * R + 0.7152f * G + 0.0722f * B, 0.0f, 255.0f);
					const float w = wy * edge_weight(c, fw, feather);
					drow[c] = (w >= 1.0f) ? static_cast<uint8_t>(std::lround(Y))
					                      : static_cast<uint8_t>(std::lround(drow[c] * (1.0f - w) + Y * w));
				}
			}
			const uint16_t uv_h = fh / 2;
			const uint16_t uv_w = fw / 2;
			const uint16_t uv_f = feather / 2;
			const uint16_t uv_y0 = fy / 2;
			for (uint16_t r = 0; r < uv_h; ++r)
			{
				const float wy = edge_weight(r, uv_h, uv_f);
				uint8_t * drow = dst_uv + size_t(uv_y0 + r) * extent.width + fx;
				const uint8_t * s0 = raw_ptr + size_t(r * 2) * fw * 3;
				const uint8_t * s1 = raw_ptr + size_t(r * 2 + 1) * fw * 3;
				for (uint16_t c = 0; c < uv_w; ++c)
				{
					const size_t i0 = size_t(c * 2) * 3;
					const size_t i1 = size_t(c * 2 + 1) * 3;
					const float R = 0.25f * (s0[i0] + s0[i1] + s1[i0] + s1[i1]);
					const float G = 0.25f * (s0[i0 + 1] + s0[i1 + 1] + s1[i0 + 1] + s1[i1 + 1]);
					const float B = 0.25f * (s0[i0 + 2] + s0[i1 + 2] + s1[i0 + 2] + s1[i1 + 2]);
					const float Cb = std::clamp(128.0f - 0.114572f * R - 0.385428f * G + 0.500000f * B, 0.0f, 255.0f);
					const float Cr = std::clamp(128.0f + 0.500000f * R - 0.454153f * G - 0.045847f * B, 0.0f, 255.0f);
					const float w = wy * edge_weight(c, uv_w, uv_f);
					if (w >= 1.0f)
					{
						drow[2 * c + 0] = static_cast<uint8_t>(std::lround(Cb));
						drow[2 * c + 1] = static_cast<uint8_t>(std::lround(Cr));
					}
					else
					{
						drow[2 * c + 0] = static_cast<uint8_t>(std::lround(drow[2 * c + 0] * (1.0f - w) + Cb * w));
						drow[2 * c + 1] = static_cast<uint8_t>(std::lround(drow[2 * c + 1] * (1.0f - w) + Cr * w));
					}
				}
			}
		}
		else if (bit_depth == 8)
		{
			const uint8_t * raw_y = raw_ptr;
			const uint8_t * raw_uv = raw_ptr + size_t(fw) * fh;
			uint8_t * dst_uv = dst_mapped + y_count;

			// Luma (Y)
			for (uint16_t r = 0; r < fh; ++r)
			{
				const float wy = edge_weight(r, fh, feather);
				uint8_t * drow = dst_mapped + size_t(fy + r) * extent.width + fx;
				const uint8_t * srow = raw_y + size_t(r) * fw;
				if (wy >= 1.0f && feather * 2 < fw)
				{
					// Fast lossless memcpy for the unfeathered core
					std::memcpy(drow + feather, srow + feather, fw - feather * 2);
					for (uint16_t c = 0; c < feather; ++c)
					{
						const float wx = edge_weight(c, fw, feather);
						drow[c] = static_cast<uint8_t>(std::lround(drow[c] * (1.0f - wx) + srow[c] * wx));
						const uint16_t rc = fw - 1 - c;
						drow[rc] = static_cast<uint8_t>(std::lround(drow[rc] * (1.0f - wx) + srow[rc] * wx));
					}
				}
				else
				{
					for (uint16_t c = 0; c < fw; ++c)
					{
						const float w = wy * edge_weight(c, fw, feather);
						drow[c] = static_cast<uint8_t>(std::lround(drow[c] * (1.0f - w) + srow[c] * w));
					}
				}
			}

			// Chroma (interleaved CbCr)
			const uint16_t uv_h = fh / 2;
			const uint16_t uv_w = fw / 2;
			const uint16_t uv_f = feather / 2;
			const uint16_t uv_y0 = fy / 2;
			for (uint16_t r = 0; r < uv_h; ++r)
			{
				const float wy = edge_weight(r, uv_h, uv_f);
				uint8_t * drow = dst_uv + size_t(uv_y0 + r) * extent.width + fx;
				const uint8_t * srow = raw_uv + size_t(r) * fw;
				if (wy >= 1.0f && uv_f * 2 < uv_w)
				{
					std::memcpy(drow + uv_f * 2, srow + uv_f * 2, (uv_w - uv_f * 2) * 2);
					for (uint16_t c = 0; c < uv_f; ++c)
					{
						const float wx = edge_weight(c, uv_w, uv_f);
						const uint16_t rc = uv_w - 1 - c;
						for (int k = 0; k < 2; ++k)
						{
							drow[2 * c + k] = static_cast<uint8_t>(std::lround(drow[2 * c + k] * (1.0f - wx) + srow[2 * c + k] * wx));
							drow[2 * rc + k] = static_cast<uint8_t>(std::lround(drow[2 * rc + k] * (1.0f - wx) + srow[2 * rc + k] * wx));
						}
					}
				}
				else
				{
					for (uint16_t c = 0; c < uv_w; ++c)
					{
						const float w = wy * edge_weight(c, uv_w, uv_f);
						for (int k = 0; k < 2; ++k)
							drow[2 * c + k] = static_cast<uint8_t>(std::lround(drow[2 * c + k] * (1.0f - w) + srow[2 * c + k] * w));
					}
				}
			}

			// Optional 3 px bright cyan/green debug highlight box around RAW fovea rect (NV12)
			if ((fflags & PYROWAVE_FLAG_FOVEA_DEBUG_BOX) != 0u)
			{
				const uint16_t bw = std::min<uint16_t>(3, std::min(fw, fh) / 4);
				for (uint16_t r = 0; r < fh; ++r)
				{
					uint8_t * yrow = dst_mapped + size_t(fy + r) * extent.width + fx;
					if (r < bw || r >= fh - bw)
					{
						std::memset(yrow, 215, fw);
					}
					else
					{
						std::memset(yrow, 215, bw);
						std::memset(yrow + fw - bw, 215, bw);
					}
				}
				const uint16_t uv_bw = std::max<uint16_t>(1, bw / 2);
				for (uint16_t r = 0; r < uv_h; ++r)
				{
					uint8_t * uvrow = dst_uv + size_t(uv_y0 + r) * extent.width + fx;
					for (uint16_t c = 0; c < uv_w; ++c)
					{
						if (r < uv_bw || r >= uv_h - uv_bw || c < uv_bw || c >= uv_w - uv_bw)
						{
							uvrow[2 * c + 0] = 100; // Cb (cyan/green)
							uvrow[2 * c + 1] = 40;  // Cr (green)
						}
					}
				}
			}
		}
		else
		{
			// 10-bit P010 raw fovea composite
			const auto * raw_y = reinterpret_cast<const uint16_t *>(raw_ptr);
			const auto * raw_uv = raw_y + size_t(fw) * fh;
			auto * dst_y = reinterpret_cast<uint16_t *>(dst_mapped);
			auto * dst_uv = dst_y + y_count;

			for (uint16_t r = 0; r < fh; ++r)
			{
				const float wy = edge_weight(r, fh, feather);
				uint16_t * drow = dst_y + size_t(fy + r) * extent.width + fx;
				const uint16_t * srow = raw_y + size_t(r) * fw;
				if (wy >= 1.0f && feather * 2 < fw)
				{
					std::memcpy(drow + feather, srow + feather, (fw - feather * 2) * sizeof(uint16_t));
					for (uint16_t c = 0; c < feather; ++c)
					{
						const float wx = edge_weight(c, fw, feather);
						const uint16_t rc = fw - 1 - c;
						drow[c] = static_cast<uint16_t>(std::lround(drow[c] * (1.0f - wx) + srow[c] * wx));
						drow[rc] = static_cast<uint16_t>(std::lround(drow[rc] * (1.0f - wx) + srow[rc] * wx));
					}
				}
				else
				{
					for (uint16_t c = 0; c < fw; ++c)
					{
						const float w = wy * edge_weight(c, fw, feather);
						drow[c] = static_cast<uint16_t>(std::lround(drow[c] * (1.0f - w) + srow[c] * w));
					}
				}
			}

			const uint16_t uv_h = fh / 2;
			const uint16_t uv_w = fw / 2;
			const uint16_t uv_f = feather / 2;
			const uint16_t uv_y0 = fy / 2;
			for (uint16_t r = 0; r < uv_h; ++r)
			{
				const float wy = edge_weight(r, uv_h, uv_f);
				uint16_t * drow = dst_uv + size_t(uv_y0 + r) * extent.width + fx;
				const uint16_t * srow = raw_uv + size_t(r) * fw;
				if (wy >= 1.0f && uv_f * 2 < uv_w)
				{
					std::memcpy(drow + uv_f * 2, srow + uv_f * 2, (uv_w - uv_f * 2) * 2 * sizeof(uint16_t));
					for (uint16_t c = 0; c < uv_f; ++c)
					{
						const float wx = edge_weight(c, uv_w, uv_f);
						const uint16_t rc = uv_w - 1 - c;
						for (int k = 0; k < 2; ++k)
						{
							drow[2 * c + k] = static_cast<uint16_t>(std::lround(drow[2 * c + k] * (1.0f - wx) + srow[2 * c + k] * wx));
							drow[2 * rc + k] = static_cast<uint16_t>(std::lround(drow[2 * rc + k] * (1.0f - wx) + srow[2 * rc + k] * wx));
						}
					}
				}
				else
				{
					for (uint16_t c = 0; c < uv_w; ++c)
					{
						const float w = wy * edge_weight(c, uv_w, uv_f);
						for (int k = 0; k < 2; ++k)
							drow[2 * c + k] = static_cast<uint16_t>(std::lround(drow[2 * c + k] * (1.0f - w) + srow[2 * c + k] * w));
					}
				}
			}

			// Optional 3 px bright cyan/green debug highlight box around RAW fovea rect (P010)
			if ((fflags & PYROWAVE_FLAG_FOVEA_DEBUG_BOX) != 0u)
			{
				const uint16_t bw = std::min<uint16_t>(3, std::min(fw, fh) / 4);
				for (uint16_t r = 0; r < fh; ++r)
				{
					uint16_t * yrow = dst_y + size_t(fy + r) * extent.width + fx;
					for (uint16_t c = 0; c < fw; ++c)
					{
						if (r < bw || r >= fh - bw || c < bw || c >= fw - bw)
							yrow[c] = static_cast<uint16_t>(215u << 8);
					}
				}
				const uint16_t uv_bw = std::max<uint16_t>(1, bw / 2);
				for (uint16_t r = 0; r < uv_h; ++r)
				{
					uint16_t * uvrow = dst_uv + size_t(uv_y0 + r) * extent.width + fx;
					for (uint16_t c = 0; c < uv_w; ++c)
					{
						if (r < uv_bw || r >= uv_h - uv_bw || c < uv_bw || c >= uv_w - uv_bw)
						{
							uvrow[2 * c + 0] = static_cast<uint16_t>(100u << 8);
							uvrow[2 * c + 1] = static_cast<uint16_t>(40u << 8);
						}
					}
				}
			}
		}
	}
	auto handle = std::make_shared<pyrowave_blit_handle>(
	        job.feedback,
	        job.view_info,
	        *item->view_full,
	        item->image,
	        extent,
	        item->current_layout,
	        *item->semaphore,
	        item->semaphore_val,
	        item->free);

	if ((fflags & PYROWAVE_FLAG_FOVEA_WARP) != 0 && fw > 0 && fh > 0 && stream_index < 2)
	{
		const float inv_w = 1.0f / float(extent.width);
		const float inv_h = 1.0f / float(extent.height);
		handle->warp_params = {
		        (float(fx) + float(fw) * 0.5f) * inv_w,
		        (float(fy) + float(fh) * 0.5f) * inv_h,
		        0.85f,
		        0.0f,
		};
		handle->fovea_rect = {
		        float(fx) * inv_w,
		        float(fy) * inv_h,
		        float(fx + fw) * inv_w,
		        float(fy + fh) * inv_h,
		};
	}

	cmd.reset();
	cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

	if (item->current_layout != vk::ImageLayout::eTransferDstOptimal)
	{
		item->current_layout = vk::ImageLayout::eTransferDstOptimal;
		vk::ImageMemoryBarrier barrier{
		        .srcAccessMask = vk::AccessFlagBits::eNone,
		        .dstAccessMask = vk::AccessFlagBits::eMemoryWrite,
		        .oldLayout = vk::ImageLayout::eUndefined,
		        .newLayout = item->current_layout,
		        .image = item->image,
		        .subresourceRange = {
		                .aspectMask = vk::ImageAspectFlagBits::eColor,
		                .levelCount = 1,
		                .layerCount = 1,
		        },
		};
		cmd.pipelineBarrier(
		        vk::PipelineStageFlagBits::eAllCommands,
		        vk::PipelineStageFlagBits::eTransfer,
		        {},
		        {},
		        {},
		        barrier);
	}

	const vk::DeviceSize bytes_per_sample = (bit_depth == 10) ? 2 : 1;
	const vk::DeviceSize y_bytes = vk::DeviceSize(extent.width) * extent.height * bytes_per_sample;
	std::array regions{
	        vk::BufferImageCopy{
	                .imageSubresource = {
	                        .aspectMask = vk::ImageAspectFlagBits::ePlane0,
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
	                        .layerCount = 1,
	                },
	                .imageExtent = {
	                        .width = extent.width / 2u,
	                        .height = extent.height / 2u,
	                        .depth = 1,
	                },
	        },
	};

	cmd.copyBufferToImage(
	        staging[0],
	        item->image,
	        item->current_layout,
	        stream_index < 2 ? 2 : 1,
	        regions.data());

	vk::ImageMemoryBarrier barrier{
	        .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
	        .dstAccessMask = vk::AccessFlagBits::eMemoryRead,
	        .oldLayout = item->current_layout,
	        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	        .image = item->image,
	        .subresourceRange = {
	                .aspectMask = vk::ImageAspectFlagBits::eColor,
	                .levelCount = 1,
	                .layerCount = 1,
	        },
	};
	item->current_layout = barrier.newLayout;
	cmd.pipelineBarrier(
	        vk::PipelineStageFlagBits::eTransfer,
	        vk::PipelineStageFlagBits::eFragmentShader,
	        {},
	        {},
	        {},
	        barrier);

	cmd.end();

	device.resetFences(*fence);
	application::get_queue().lock()->submit(
	        vk::StructureChain{
	                vk::SubmitInfo{
	                        .commandBufferCount = 1,
	                        .pCommandBuffers = &cmd,
	                        .signalSemaphoreCount = 1,
	                        .pSignalSemaphores = &*item->semaphore,
	                },
	                vk::TimelineSemaphoreSubmitInfo{
	                        .signalSemaphoreValueCount = 1,
	                        .pSignalSemaphoreValues = &++item->semaphore_val,
	                },
	        }
	                .get(),
	        *fence);

	if (auto scene = weak_scene.lock())
		scene->push_blit_handle(accumulator, std::move(handle));

	// Update live PyroWave HUD stats (decode ms, drop rate, Peripheral vs. RAW Fovea Mbps)
	{
		const auto t_dec1 = std::chrono::steady_clock::now();
		const float dec_ms = std::chrono::duration<float, std::milli>(t_dec1 - t_dec0).count();
		const size_t periph_b = (total_frame_bytes > raw_fovea_bytes) ? (total_frame_bytes - raw_fovea_bytes) : 0;
		std::lock_guard<std::mutex> lk(g_pw_stats_mtx);
		g_pw_stats.decode_ms = (g_pw_stats.frames_decoded == 0) ? dec_ms : (g_pw_stats.decode_ms * 0.85f + dec_ms * 0.15f);
		g_pw_stats.frames_decoded++;
		g_pw_stats.rgb444 = (fflags & PYROWAVE_FLAG_FOVEA_RGB444) != 0;
		g_pw_stats.warped = (fflags & PYROWAVE_FLAG_FOVEA_WARP) != 0;
		if (stream_index == 0)
		{
			const float dt = (g_pw_last_frame_tp.time_since_epoch().count() > 0)
			                         ? std::chrono::duration<float>(t_dec1 - g_pw_last_frame_tp).count()
			                         : (1.0f / 90.0f);
			g_pw_last_frame_tp = t_dec1;
			const float fps = (dt > 1e-4f) ? std::clamp(1.0f / dt, 10.0f, 144.0f) : 90.0f;
			const float inst_p = float(periph_b) * 2.0f * 8.0f * fps / 1e6f;
			const float inst_r = float(raw_fovea_bytes) * 2.0f * 8.0f * fps / 1e6f;
			g_pw_stats.periph_mbps = (g_pw_stats.periph_mbps < 0.1f) ? inst_p : (g_pw_stats.periph_mbps * 0.9f + inst_p * 0.1f);
			g_pw_stats.raw_fovea_mbps = (g_pw_stats.raw_fovea_mbps < 0.1f) ? inst_r : (g_pw_stats.raw_fovea_mbps * 0.9f + inst_r * 0.1f);
		}
	}

	std::swap(staging[0], staging[1]);
}

pyrowave_decoder::live_stats pyrowave_decoder::get_live_stats()
{
	std::lock_guard<std::mutex> lk(g_pw_stats_mtx);
	return g_pw_stats;
}

pyrowave_decoder::image * pyrowave_decoder::get_free()
{
	for (auto & item: image_pool)
	{
		if (item.free.exchange(false))
			return &item;
	}
	return nullptr;
}

} // namespace wivrn

#endif // WIVRN_USE_PYROWAVE
