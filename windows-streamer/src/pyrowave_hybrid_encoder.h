#pragma once

#include <vulkan/vulkan.h>
#include <pyrowave.h>

#include <cstdint>
#include <mutex>
#include <vector>

namespace wivrn_win
{

constexpr uint32_t PYROWAVE_FRAME_MAGIC = 0x57525950u;    // "PYRW" (v2)
constexpr uint32_t PYROWAVE_FRAME_MAGIC_V3 = 0x58525950u; // "PYRX" (v3: includes u16 width, u16 height for auto-sync)
constexpr size_t PYROWAVE_PACKET_BOUNDARY = 1200;
constexpr uint16_t PYROWAVE_FLAG_NATIVE_FOV = 1u;
constexpr uint16_t PYROWAVE_FLAG_FOVEA_RGB8 = 2u;
constexpr uint16_t PYROWAVE_FLAG_FOVEA_DEBUG_BOX = 4u;
constexpr uint16_t PYROWAVE_FLAG_HAS_POSE_QUAT = 8u;
constexpr uint16_t PYROWAVE_FLAG_FOVEA_WARP = 16u;
constexpr float PYROWAVE_FOVEA_WARP_K = 0.85f;

struct HybridEncodeParams
{
	uint32_t width = 2160;
	uint32_t height = 2160;
	uint32_t target_bitrate_bps = 75'000'000; // Per-eye PyroWave peripheral budget
	float fps = 90.0f;
	uint16_t fovea_raw_size = 384;
	uint16_t fovea_feather = 16;
	float cpd_nyquist = 22.0f;
	float chroma_cpd_scale = 1.25f;
	bool fovea_rgb444 = true; // True uncompressed 24-bit RGB 4:4:4 fovea (bit 1 in frame_flags)
	bool fovea_warp = true;   // Non-linear parafoveal warp + core bit reclamation (bit 4 in frame_flags)
};

/// Encodes one eye frame into WiVRn's exact PYRW v2 wire format:
/// [u32 magic][u32 pkt_count][u16 pkt_len, pkt_bytes...][u16 fx,fy,fw,fh,feather,flags][raw NV12 fovea]
class PyroWaveHybridEncoder
{
public:
	explicit PyroWaveHybridEncoder(const HybridEncodeParams & params);
	~PyroWaveHybridEncoder();

	PyroWaveHybridEncoder(const PyroWaveHybridEncoder &) = delete;
	PyroWaveHybridEncoder & operator=(const PyroWaveHybridEncoder &) = delete;

	/// Converts RGBA8/BGRA8 eye pixels to full-range BT.709 NV12 and encodes with PyroWave + RAW Fovea.
	/// `gaze_u`, `gaze_v` in [0..1] specify live eye-tracked fovea center (0.5, 0.5 = center).
	/// `frame_flags`: bit 0 = native asymmetric client FOV matched (1:1 blit without reprojection).
	bool encode_rgba(
	        const uint8_t * rgba,
	        uint32_t row_pitch_bytes,
	        bool is_bgra,
	        float gaze_u,
	        float gaze_v,
	        std::vector<uint8_t> & out_wire_frame,
	        uint16_t frame_flags = 0,
	        const float * pose_quat = nullptr);

	/// Encodes directly from an already-converted NV12 buffer (Y plane + interleaved CbCr plane).
	bool encode_nv12(
	        const uint8_t * nv12,
	        float gaze_u,
	        float gaze_v,
	        std::vector<uint8_t> & out_wire_frame,
	        uint16_t frame_flags = 0,
	        const float * pose_quat = nullptr);

	/// Live hot-update of bitrate, RAW fovea size/feather/format, and CSF tuning (zero restart needed).
	void update_runtime_params(
	        uint32_t target_bitrate_bps,
	        uint16_t fovea_raw_size,
	        uint16_t fovea_feather,
	        float cpd_nyquist,
	        float chroma_cpd_scale,
	        bool fovea_rgb444 = true,
	        bool fovea_warp = true);

	uint32_t width() const { return params_.width; }
	uint32_t height() const { return params_.height; }

private:
	bool encode_internal(
	        const uint8_t * nv12,
	        const uint8_t * rgba,
	        uint32_t rgba_row_pitch,
	        bool is_bgra,
	        float gaze_u,
	        float gaze_v,
	        std::vector<uint8_t> & out_wire_frame,
	        uint16_t frame_flags,
	        const float * pose_quat);
	mutable std::mutex param_mtx_;
	HybridEncodeParams params_;
	pyrowave_device pw_device_ = nullptr;
	pyrowave_encoder pw_encoder_ = nullptr;

	std::vector<uint8_t> nv12_scratch_;
	std::vector<pyrowave_packet> packets_;
	std::vector<uint8_t> raw_bitstream_;
};

/// Reference decoder matching `client/decoder/pyrowave_decoder.cpp` for local GPU round-trip verification.
bool decode_hybrid_pyrw_frame_nv12(
        const uint8_t * wire,
        size_t wire_size,
        uint32_t width,
        uint32_t height,
        std::vector<uint8_t> & out_nv12,
        uint16_t * out_fx = nullptr,
        uint16_t * out_fy = nullptr,
        uint16_t * out_fw = nullptr,
        uint16_t * out_fh = nullptr);

} // namespace wivrn_win
