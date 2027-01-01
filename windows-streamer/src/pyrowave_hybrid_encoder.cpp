#include "pyrowave_hybrid_encoder.h"

#include <ppl.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace wivrn_win
{

namespace
{
inline uint8_t clamp_u8(int v)
{
	return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

inline float edge_weight(uint16_t pos, uint16_t len, uint16_t f)
{
	if (f == 0)
		return 1.0f;
	const uint16_t d = std::min<uint16_t>(pos, len - 1 - pos);
	if (d >= f)
		return 1.0f;
	const float t = (float(d) + 0.5f) / float(f);
	return 0.5f - 0.5f * std::cos(t * 3.14159265f);
}

// Forward rational foveation warp: display u -> encoded u_enc (higher density near center c)
inline float warp_axis(float u, float c, float k)
{
	c = std::clamp(c, 0.05f, 0.95f);
	if (u < c)
	{
		float s = std::clamp((c - u) / c, 0.0f, 1.0f);
		float se = ((1.0f + k) * s) / (1.0f + k * s);
		return c * (1.0f - se);
	}
	else
	{
		float span = 1.0f - c;
		float s = std::clamp((u - c) / span, 0.0f, 1.0f);
		float se = ((1.0f + k) * s) / (1.0f + k * s);
		return c + span * se;
	}
}

// Exact analytic inverse: encoded u_enc -> display source u
inline float unwarp_axis(float ue, float c, float k)
{
	c = std::clamp(c, 0.05f, 0.95f);
	if (ue < c)
	{
		float se = std::clamp((c - ue) / c, 0.0f, 1.0f);
		float s = se / (1.0f + k - k * se);
		return c * (1.0f - s);
	}
	else
	{
		float span = 1.0f - c;
		float se = std::clamp((ue - c) / span, 0.0f, 1.0f);
		float s = se / (1.0f + k - k * se);
		return c + span * s;
	}
}
} // namespace

PyroWaveHybridEncoder::PyroWaveHybridEncoder(const HybridEncodeParams & params) :
        params_(params)
{
	params_.width &= ~1u;
	params_.height &= ~1u;
	params_.fovea_raw_size &= ~uint16_t(1);

	if (pyrowave_create_default_device(&pw_device_) != PYROWAVE_SUCCESS || !pw_device_)
		throw std::runtime_error("pyrowave_create_default_device failed (ensure Vulkan 1.3 GPU driver is installed)");

	pyrowave_encoder_create_info info{};
	info.device = pw_device_;
	info.width = static_cast<int>(params_.width);
	info.height = static_cast<int>(params_.height);
	info.chroma = PYROWAVE_CHROMA_SUBSAMPLING_420;

	if (pyrowave_encoder_create(&info, &pw_encoder_) != PYROWAVE_SUCCESS || !pw_encoder_)
	{
		pyrowave_device_destroy(pw_device_);
		pw_device_ = nullptr;
		throw std::runtime_error("pyrowave_encoder_create failed");
	}

	pyrowave_encoder_set_csf_params(pw_encoder_, params_.cpd_nyquist, params_.chroma_cpd_scale);
	nv12_scratch_.resize(size_t(params_.width) * params_.height * 3 / 2);
}

PyroWaveHybridEncoder::~PyroWaveHybridEncoder()
{
	if (pw_encoder_)
		pyrowave_encoder_destroy(pw_encoder_);
	if (pw_device_)
		pyrowave_device_destroy(pw_device_);
}

void PyroWaveHybridEncoder::update_runtime_params(
        uint32_t target_bitrate_bps,
        uint16_t fovea_raw_size,
        uint16_t fovea_feather,
        float cpd_nyquist,
        float chroma_cpd_scale,
        bool fovea_rgb444,
        bool fovea_warp)
{
	std::lock_guard<std::mutex> lock(param_mtx_);
	params_.target_bitrate_bps = std::clamp(target_bitrate_bps, 5'000'000u, 500'000'000u);
	params_.fovea_raw_size = static_cast<uint16_t>(std::clamp<uint32_t>(fovea_raw_size, 0u, 1024u) & ~1u);
	params_.fovea_feather = static_cast<uint16_t>(std::clamp<uint32_t>(fovea_feather, 0u, 64u));
	const bool csf_changed = (std::abs(params_.cpd_nyquist - cpd_nyquist) > 1e-3f) ||
	                         (std::abs(params_.chroma_cpd_scale - chroma_cpd_scale) > 1e-3f);
	params_.cpd_nyquist = std::clamp(cpd_nyquist, 4.0f, 64.0f);
	params_.chroma_cpd_scale = std::clamp(chroma_cpd_scale, 0.5f, 4.0f);
	params_.fovea_rgb444 = fovea_rgb444;
	params_.fovea_warp = fovea_warp;
	if (csf_changed && pw_encoder_)
		pyrowave_encoder_set_csf_params(pw_encoder_, params_.cpd_nyquist, params_.chroma_cpd_scale);
}

bool PyroWaveHybridEncoder::encode_rgba(
        const uint8_t * rgba,
        uint32_t row_pitch_bytes,
        bool is_bgra,
        float gaze_u,
        float gaze_v,
        std::vector<uint8_t> & out_wire_frame,
        uint16_t frame_flags,
        const float * pose_quat)
{
	const uint32_t w = params_.width;
	const uint32_t h = params_.height;
	bool do_warp = false;
	uint16_t f_sz = 0, f_fth = 0;
	{
		std::lock_guard<std::mutex> lock(param_mtx_);
		do_warp = params_.fovea_warp;
		f_sz = params_.fovea_raw_size;
		f_fth = params_.fovea_feather;
	}
	uint8_t * y_plane = nv12_scratch_.data();
	uint8_t * uv_plane = y_plane + size_t(w) * h;

	const int r_off = is_bgra ? 2 : 0;
	const int g_off = 1;
	const int b_off = is_bgra ? 0 : 2;

	// Precompute 1D unwarp lookup tables (zero inner-loop float math!)
	std::vector<uint32_t> x_lut(w);
	std::vector<uint32_t> y_lut(h);
	const float gu = std::clamp(gaze_u, 0.05f, 0.95f);
	const float gv = std::clamp(gaze_v, 0.05f, 0.95f);
	if (do_warp)
	{
		frame_flags |= PYROWAVE_FLAG_FOVEA_WARP;
		for (uint32_t x = 0; x < w; ++x)
		{
			float us = unwarp_axis((float(x) + 0.5f) / float(w), gu, PYROWAVE_FOVEA_WARP_K);
			x_lut[x] = std::min<uint32_t>(w - 1, static_cast<uint32_t>(us * float(w)));
		}
		for (uint32_t y = 0; y < h; ++y)
		{
			float vs = unwarp_axis((float(y) + 0.5f) / float(h), gv, PYROWAVE_FOVEA_WARP_K);
			y_lut[y] = std::min<uint32_t>(h - 1, static_cast<uint32_t>(vs * float(h)));
		}
	}
	else
	{
		frame_flags &= static_cast<uint16_t>(~PYROWAVE_FLAG_FOVEA_WARP);
	}

	// Compute overwritten RAW fovea inner core bounds in encoded NV12 coordinates
	// so PyroWave spends ~0 bits on pixels that will be 100% replaced by RAW 4:4:4 fovea
	uint32_t core_x0 = w, core_x1 = 0, core_y0 = h, core_y1 = 0;
	uint8_t core_y_dc = 128, core_cb_dc = 128, core_cr_dc = 128;
	if (f_sz > 0)
	{
		const uint32_t fw = std::min<uint32_t>(f_sz, w) & ~1u;
		const uint32_t fh = std::min<uint32_t>(f_sz, h) & ~1u;
		const uint32_t cx = static_cast<uint32_t>(gu * float(w));
		const uint32_t cy = static_cast<uint32_t>(gv * float(h));
		const uint32_t fx = static_cast<uint32_t>(std::clamp<int32_t>(int32_t(cx) - int32_t(fw) / 2, 0, int32_t(w) - int32_t(fw))) & ~1u;
		const uint32_t fy = static_cast<uint32_t>(std::clamp<int32_t>(int32_t(cy) - int32_t(fh) / 2, 0, int32_t(h) - int32_t(fh))) & ~1u;
		const uint32_t margin = std::min<uint32_t>(f_fth + 12u, std::min(fw, fh) / 2);
		if (margin * 2 + 16 < fw && margin * 2 + 16 < fh)
		{
			float u0 = float(fx + margin) / float(w);
			float u1 = float(fx + fw - margin) / float(w);
			float v0 = float(fy + margin) / float(h);
			float v1 = float(fy + fh - margin) / float(h);
			if (do_warp)
			{
				u0 = warp_axis(u0, gu, PYROWAVE_FOVEA_WARP_K);
				u1 = warp_axis(u1, gu, PYROWAVE_FOVEA_WARP_K);
				v0 = warp_axis(v0, gv, PYROWAVE_FOVEA_WARP_K);
				v1 = warp_axis(v1, gv, PYROWAVE_FOVEA_WARP_K);
			}
			core_x0 = static_cast<uint32_t>(u0 * float(w)) & ~1u;
			core_x1 = static_cast<uint32_t>(u1 * float(w)) & ~1u;
			core_y0 = static_cast<uint32_t>(v0 * float(h)) & ~1u;
			core_y1 = static_cast<uint32_t>(v1 * float(h)) & ~1u;
			// Sample center pixel DC color for seamless wavelet zero-detail fill
			const uint8_t * cp = rgba + size_t(std::min(cy, h - 1)) * row_pitch_bytes + size_t(std::min(cx, w - 1)) * 4;
			int cr = cp[r_off], cg = cp[g_off], cb = cp[b_off];
			core_y_dc = clamp_u8((54 * cr + 183 * cg + 18 * cb + 128) >> 8);
			core_cb_dc = clamp_u8(((-29 * cr - 99 * cg + 128 * cb + 128) >> 8) + 128);
			core_cr_dc = clamp_u8(((128 * cr - 116 * cg - 12 * cb + 128) >> 8) + 128);
		}
	}

	// Multi-threaded full-range BT.709 RGB -> (optionally fovea-warped) NV12
	// + bit-reclaiming inner core flatten + gentle far-periphery low-pass
	const uint32_t block_rows = 64;
	const uint32_t num_blocks = (h + block_rows - 1) / block_rows;
	concurrency::parallel_for(uint32_t(0), num_blocks, [&](uint32_t blk) {
		const uint32_t y_start = blk * block_rows;
		const uint32_t y_end = std::min(y_start + block_rows, h);
		for (uint32_t y = y_start; y < y_end; y += 2)
		{
			const uint8_t * src0 = rgba + size_t(do_warp ? y_lut[y] : y) * row_pitch_bytes;
			const uint8_t * src1 = rgba + size_t(do_warp ? y_lut[y + 1] : (y + 1)) * row_pitch_bytes;
			uint8_t * dy0 = y_plane + size_t(y) * w;
			uint8_t * dy1 = y_plane + size_t(y + 1) * w;
			uint8_t * duv = uv_plane + size_t(y / 2) * w;

			const bool in_core_y = (y >= core_y0 && y + 1 < core_y1);
			const float ny = (float(y) / float(h)) - gv;

			for (uint32_t x = 0; x < w; x += 2)
			{
				if (in_core_y && x >= core_x0 && x + 1 < core_x1)
				{
					dy0[x] = core_y_dc;
					dy0[x + 1] = core_y_dc;
					dy1[x] = core_y_dc;
					dy1[x + 1] = core_y_dc;
					duv[x] = core_cb_dc;
					duv[x + 1] = core_cr_dc;
					continue;
				}

				const uint32_t sx0 = do_warp ? x_lut[x] : x;
				const uint32_t sx1 = do_warp ? x_lut[x + 1] : (x + 1);
				const uint8_t * p00 = src0 + size_t(sx0) * 4;
				const uint8_t * p01 = src0 + size_t(sx1) * 4;
				const uint8_t * p10 = src1 + size_t(sx0) * 4;
				const uint8_t * p11 = src1 + size_t(sx1) * 4;

				int r00 = p00[r_off], g00 = p00[g_off], b00 = p00[b_off];
				int r01 = p01[r_off], g01 = p01[g_off], b01 = p01[b_off];
				int r10 = p10[r_off], g10 = p10[g_off], b10 = p10[b_off];
				int r11 = p11[r_off], g11 = p11[g_off], b11 = p11[b_off];

				int r = (r00 + r01 + r10 + r11 + 2) >> 2;
				int g = (g00 + g01 + g10 + g11 + 2) >> 2;
				int b = (b00 + b01 + b10 + b11 + 2) >> 2;

				// Gently low-pass far periphery (> 0.36 radial distance from gaze) so PyroWave pours bits into parafovea
				const float nx = (float(x) / float(w)) - gu;
				const float r2 = nx * nx + ny * ny;
				if (r2 > 0.13f) // r > ~0.36
				{
					uint8_t yavg = clamp_u8((54 * r + 183 * g + 18 * b + 128) >> 8);
					dy0[x] = yavg;
					dy0[x + 1] = yavg;
					dy1[x] = yavg;
					dy1[x + 1] = yavg;
				}
				else
				{
					dy0[x]     = clamp_u8((54 * r00 + 183 * g00 + 18 * b00 + 128) >> 8);
					dy0[x + 1] = clamp_u8((54 * r01 + 183 * g01 + 18 * b01 + 128) >> 8);
					dy1[x]     = clamp_u8((54 * r10 + 183 * g10 + 18 * b10 + 128) >> 8);
					dy1[x + 1] = clamp_u8((54 * r11 + 183 * g11 + 18 * b11 + 128) >> 8);
				}

				duv[x]     = clamp_u8(((-29 * r - 99 * g + 128 * b + 128) >> 8) + 128);
				duv[x + 1] = clamp_u8(((128 * r - 116 * g - 12 * b + 128) >> 8) + 128);
			}
		}
	});

	return encode_internal(nv12_scratch_.data(), rgba, row_pitch_bytes, is_bgra, gaze_u, gaze_v, out_wire_frame, frame_flags, pose_quat);
}

bool PyroWaveHybridEncoder::encode_nv12(
        const uint8_t * nv12,
        float gaze_u,
        float gaze_v,
        std::vector<uint8_t> & out_wire_frame,
        uint16_t frame_flags,
        const float * pose_quat)
{
	return encode_internal(nv12, nullptr, 0, false, gaze_u, gaze_v, out_wire_frame, frame_flags, pose_quat);
}

bool PyroWaveHybridEncoder::encode_internal(
        const uint8_t * nv12,
        const uint8_t * rgba,
        uint32_t rgba_row_pitch,
        bool is_bgra,
        float gaze_u,
        float gaze_v,
        std::vector<uint8_t> & out_wire_frame,
        uint16_t frame_flags,
        const float * pose_quat)
{
	HybridEncodeParams local_params;
	{
		std::lock_guard<std::mutex> lock(param_mtx_);
		local_params = params_;
	}
	const uint32_t w = local_params.width;
	const uint32_t h = local_params.height;
	const size_t y_bytes = size_t(w) * h;

	pyrowave_cpu_buffer cpu_buf{};
	cpu_buf.width = static_cast<int>(w);
	cpu_buf.height = static_cast<int>(h);
	cpu_buf.format = PYROWAVE_CPU_BUFFER_FORMAT_NV12;
	cpu_buf.data[0] = const_cast<uint8_t *>(nv12);
	cpu_buf.row_stride_in_bytes[0] = w;
	cpu_buf.plane_size_in_bytes[0] = y_bytes;
	cpu_buf.data[1] = const_cast<uint8_t *>(nv12 + y_bytes);
	cpu_buf.row_stride_in_bytes[1] = w;
	cpu_buf.plane_size_in_bytes[1] = y_bytes / 2;

	const float fps = std::max(local_params.fps, 30.0f);
	const size_t target_bytes = std::clamp<size_t>(
	        static_cast<size_t>((double(local_params.target_bitrate_bps) / fps) / 8.0),
	        16'384,
	        2'097'152);

	pyrowave_rate_control rc{};
	rc.maximum_bitstream_size = target_bytes;

	if (pyrowave_encoder_encode_cpu(pw_encoder_, &cpu_buf, &rc) != PYROWAVE_SUCCESS)
		return false;

	size_t num_packets = 0;
	if (pyrowave_encoder_compute_num_packets(pw_encoder_, PYROWAVE_PACKET_BOUNDARY, &num_packets) != PYROWAVE_SUCCESS ||
	    num_packets == 0)
		return false;

	packets_.resize(num_packets);
	raw_bitstream_.resize(std::max(target_bytes + num_packets * 64, size_t(65'536)));

	size_t out_packets = num_packets;
	if (pyrowave_encoder_packetize(
	            pw_encoder_,
	            packets_.data(),
	            PYROWAVE_PACKET_BOUNDARY,
	            &out_packets,
	            raw_bitstream_.data(),
	            raw_bitstream_.size()) != PYROWAVE_SUCCESS ||
	    out_packets == 0)
		return false;

	uint16_t fx = 0, fy = 0, fw = 0, fh = 0;
	if (local_params.fovea_raw_size > 0)
	{
		const uint32_t cx = static_cast<uint32_t>(std::clamp(gaze_u, 0.0f, 1.0f) * float(w));
		const uint32_t cy = static_cast<uint32_t>(std::clamp(gaze_v, 0.0f, 1.0f) * float(h));
		fw = static_cast<uint16_t>(std::min<uint32_t>(local_params.fovea_raw_size, w) & ~1u);
		fh = static_cast<uint16_t>(std::min<uint32_t>(local_params.fovea_raw_size, h) & ~1u);
		const int32_t x0 = std::clamp<int32_t>(int32_t(cx) - int32_t(fw) / 2, 0, int32_t(w) - int32_t(fw));
		const int32_t y0 = std::clamp<int32_t>(int32_t(cy) - int32_t(fh) / 2, 0, int32_t(h) - int32_t(fh));
		fx = static_cast<uint16_t>(x0 & ~1);
		fy = static_cast<uint16_t>(y0 & ~1);
	}

	const bool use_rgb444 = (fw > 0 && fh > 0 && local_params.fovea_rgb444 && rgba != nullptr);
	if (use_rgb444)
		frame_flags |= PYROWAVE_FLAG_FOVEA_RGB8;
	else
		frame_flags &= static_cast<uint16_t>(~PYROWAVE_FLAG_FOVEA_RGB8);

	const bool has_pose_quat = (pose_quat != nullptr);
	if (has_pose_quat)
		frame_flags |= PYROWAVE_FLAG_HAS_POSE_QUAT;
	else
		frame_flags &= static_cast<uint16_t>(~PYROWAVE_FLAG_HAS_POSE_QUAT);

	const size_t fovea_bytes = (fw > 0 && fh > 0)
	                                   ? (use_rgb444 ? (size_t(fw) * fh * 3) : (size_t(fw) * fh * 3 / 2))
	                                   : 0;
	const size_t pose_bytes = has_pose_quat ? (sizeof(float) * 4) : 0;
	// PYRX v3 header: [u32 magic][u16 width][u16 height][u32 pkt_count]
	size_t total_wire = sizeof(uint32_t) + sizeof(uint16_t) * 2 + sizeof(uint32_t) + sizeof(uint16_t) * 6 + fovea_bytes + pose_bytes;
	for (size_t i = 0; i < out_packets; ++i)
		total_wire += sizeof(uint16_t) + packets_[i].size;

	out_wire_frame.resize(total_wire);
	uint8_t * dst = out_wire_frame.data();
	uint32_t magic = PYROWAVE_FRAME_MAGIC_V3;
	uint16_t hdr_w = static_cast<uint16_t>(w);
	uint16_t hdr_h = static_cast<uint16_t>(h);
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
		uint16_t psz = static_cast<uint16_t>(packets_[i].size);
		std::memcpy(dst, &psz, sizeof(psz));
		dst += sizeof(psz);
		std::memcpy(dst, raw_bitstream_.data() + packets_[i].offset, packets_[i].size);
		dst += packets_[i].size;
	}

	const uint16_t feather = (fw > 0 && fh > 0) ? std::min<uint16_t>(local_params.fovea_feather, std::min(fw, fh) / 4) : 0;
	const uint16_t fhdr[6] = {fx, fy, fw, fh, feather, frame_flags};
	std::memcpy(dst, fhdr, sizeof(fhdr));
	dst += sizeof(fhdr);

	if (fw > 0 && fh > 0)
	{
		if (use_rgb444)
		{
			const int r_off = is_bgra ? 2 : 0;
			const int b_off = is_bgra ? 0 : 2;
			for (uint16_t r = 0; r < fh; ++r)
			{
				const uint8_t * row = rgba + size_t(fy + r) * rgba_row_pitch + size_t(fx) * 4;
				for (uint16_t c = 0; c < fw; ++c)
				{
					dst[0] = row[r_off];
					dst[1] = row[1];
					dst[2] = row[b_off];
					dst += 3;
					row += 4;
				}
			}
		}
		else
		{
			for (uint16_t r = 0; r < fh; ++r)
			{
				std::memcpy(dst, nv12 + size_t(fy + r) * w + fx, fw);
				dst += fw;
			}
			const uint8_t * uv_src = nv12 + y_bytes;
			for (uint16_t r = 0; r < fh / 2; ++r)
			{
				std::memcpy(dst, uv_src + size_t(fy / 2 + r) * w + fx, fw);
				dst += fw;
			}
		}
	}

	if (has_pose_quat)
	{
		std::memcpy(dst, pose_quat, sizeof(float) * 4);
		dst += sizeof(float) * 4;
	}

	return true;
}

bool decode_hybrid_pyrw_frame_nv12(
        const uint8_t * wire,
        size_t wire_size,
        uint32_t width,
        uint32_t height,
        std::vector<uint8_t> & out_nv12,
        uint16_t * out_fx,
        uint16_t * out_fy,
        uint16_t * out_fw,
        uint16_t * out_fh)
{
	if (wire_size < sizeof(uint32_t) * 2)
		return false;

	uint32_t magic = 0, pkt_count = 0;
	size_t off = 0;
	std::memcpy(&magic, wire, sizeof(magic));
	off += sizeof(magic);
	if (magic == PYROWAVE_FRAME_MAGIC_V3)
	{
		if (wire_size < sizeof(uint32_t) * 2 + sizeof(uint16_t) * 2)
			return false;
		uint16_t fw_hdr = 0, fh_hdr = 0;
		std::memcpy(&fw_hdr, wire + off, sizeof(fw_hdr));
		off += sizeof(fw_hdr);
		std::memcpy(&fh_hdr, wire + off, sizeof(fh_hdr));
		off += sizeof(fh_hdr);
		if (fw_hdr > 0 && fh_hdr > 0)
		{
			width = fw_hdr;
			height = fh_hdr;
		}
		std::memcpy(&pkt_count, wire + off, sizeof(pkt_count));
		off += sizeof(pkt_count);
	}
	else if (magic == PYROWAVE_FRAME_MAGIC)
	{
		std::memcpy(&pkt_count, wire + off, sizeof(pkt_count));
		off += sizeof(pkt_count);
	}
	else
	{
		return false;
	}
	if (pkt_count == 0)
		return false;

	pyrowave_device dev = nullptr;
	pyrowave_decoder dec = nullptr;
	if (pyrowave_create_default_device(&dev) != PYROWAVE_SUCCESS || !dev)
		return false;

	pyrowave_decoder_create_info dinfo{};
	dinfo.device = dev;
	dinfo.width = static_cast<int>(width);
	dinfo.height = static_cast<int>(height);
	dinfo.chroma = PYROWAVE_CHROMA_SUBSAMPLING_420;
	dinfo.fragment_path = pyrowave_decoder_device_prefers_fragment_path(dev);

	if (pyrowave_decoder_create(&dinfo, &dec) != PYROWAVE_SUCCESS || !dec)
	{
		pyrowave_device_destroy(dev);
		return false;
	}

	for (uint32_t i = 0; i < pkt_count && off + sizeof(uint16_t) <= wire_size; ++i)
	{
		uint16_t psz = 0;
		std::memcpy(&psz, wire + off, sizeof(psz));
		off += sizeof(psz);
		if (off + psz > wire_size)
			break;
		pyrowave_decoder_push_packet(dec, wire + off, psz);
		off += psz;
	}

	const size_t y_count = size_t(width) * height;
	const size_t c_count = y_count / 4;
	out_nv12.resize(y_count + y_count / 2);
	std::vector<uint8_t> cb(c_count), cr(c_count);

	pyrowave_cpu_buffer cbuf{};
	cbuf.width = static_cast<int>(width);
	cbuf.height = static_cast<int>(height);
	cbuf.format = PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;
	cbuf.data[0] = out_nv12.data();
	cbuf.row_stride_in_bytes[0] = width;
	cbuf.plane_size_in_bytes[0] = y_count;
	cbuf.data[1] = cb.data();
	cbuf.row_stride_in_bytes[1] = width / 2;
	cbuf.plane_size_in_bytes[1] = c_count;
	cbuf.data[2] = cr.data();
	cbuf.row_stride_in_bytes[2] = width / 2;
	cbuf.plane_size_in_bytes[2] = c_count;

	bool ok = (pyrowave_decoder_decode_cpu_buffer_synchronous(dec, &cbuf) == PYROWAVE_SUCCESS);
	pyrowave_decoder_destroy(dec);
	pyrowave_device_destroy(dev);
	if (!ok)
		return false;

	uint8_t * dst_uv = out_nv12.data() + y_count;
	for (size_t i = 0; i < c_count; ++i)
	{
		dst_uv[2 * i] = cb[i];
		dst_uv[2 * i + 1] = cr[i];
	}

	// Composite RAW fovea patch if present
	if (off + sizeof(uint16_t) * 6 <= wire_size)
	{
		uint16_t fhdr[6]{};
		std::memcpy(fhdr, wire + off, sizeof(fhdr));
		off += sizeof(fhdr);
		const uint16_t fx = fhdr[0], fy = fhdr[1], fw = fhdr[2], fh = fhdr[3], feather = fhdr[4];
		const size_t expected = size_t(fw) * fh * 3 / 2;
		if (fw > 0 && fh > 0 && off + expected <= wire_size)
		{
			if (out_fx) *out_fx = fx;
			if (out_fy) *out_fy = fy;
			if (out_fw) *out_fw = fw;
			if (out_fh) *out_fh = fh;

			const uint8_t * raw_y = wire + off;
			const uint8_t * raw_uv = raw_y + size_t(fw) * fh;

			for (uint16_t r = 0; r < fh; ++r)
			{
				const float wy = edge_weight(r, fh, feather);
				uint8_t * drow = out_nv12.data() + size_t(fy + r) * width + fx;
				const uint8_t * srow = raw_y + size_t(r) * fw;
				if (wy >= 1.0f && feather * 2 < fw)
				{
					std::memcpy(drow + feather, srow + feather, fw - feather * 2);
					for (uint16_t c = 0; c < feather; ++c)
					{
						const float wx = edge_weight(c, fw, feather);
						const uint16_t rc = fw - 1 - c;
						drow[c] = static_cast<uint8_t>(std::lround(drow[c] * (1.0f - wx) + srow[c] * wx));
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

			const uint16_t uv_h = fh / 2;
			const uint16_t uv_w = fw / 2;
			const uint16_t uv_f = feather / 2;
			for (uint16_t r = 0; r < uv_h; ++r)
			{
				const float wy = edge_weight(r, uv_h, uv_f);
				uint8_t * drow = dst_uv + size_t(fy / 2 + r) * width + fx;
				const uint8_t * srow = raw_uv + size_t(r) * fw;
				for (uint16_t c = 0; c < uv_w; ++c)
				{
					const float w = wy * edge_weight(c, uv_w, uv_f);
					for (int k = 0; k < 2; ++k)
						drow[2 * c + k] = static_cast<uint8_t>(std::lround(drow[2 * c + k] * (1.0f - w) + srow[2 * c + k] * w));
				}
			}
		}
	}

	return true;
}

} // namespace wivrn_win
