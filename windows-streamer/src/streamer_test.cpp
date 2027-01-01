#include "pyrowave_hybrid_encoder.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <iostream>
#include <vector>

int main()
{
	constexpr uint32_t W = 2160;
	constexpr uint32_t H = 2160;

	wivrn_win::HybridEncodeParams params{};
	params.width = W;
	params.height = H;
	params.target_bitrate_bps = 75'000'000; // 75 Mbps/eye = 150 Mbps peripheral total
	params.fps = 90.0f;
	params.fovea_raw_size = 384;
	params.fovea_feather = 16;

	wivrn_win::PyroWaveHybridEncoder encoder(params);

	// Generate deterministic 2160x2160 NV12 eye image (smooth gradient + sharp high-freq checkerboard in fovea)
	std::vector<uint8_t> src_nv12(size_t(W) * H * 3 / 2);
	for (uint32_t y = 0; y < H; ++y)
	{
		for (uint32_t x = 0; x < W; ++x)
		{
			uint8_t val = static_cast<uint8_t>((x * 255) / W);
			if (x >= 900 && x < 1260 && y >= 900 && y < 1260)
				val = ((x ^ y) & 1) ? 235 : 20; // Sharp 1px checkerboard to prove lossless RAW fovea!
			src_nv12[size_t(y) * W + x] = val;
		}
	}
	uint8_t * uv = src_nv12.data() + size_t(W) * H;
	for (size_t i = 0; i < size_t(W) * H / 2; i += 2)
	{
		uv[i] = 110;
		uv[i + 1] = 150;
	}

	// Warmup + timed GPU encode
	std::vector<uint8_t> wire;
	std::cerr << "[1] warmup encode...\n";
	bool ok1 = encoder.encode_nv12(src_nv12.data(), 0.5f, 0.5f, wire);
	std::cerr << "[2] warmup ok=" << ok1 << " wire=" << wire.size() << "\n";
	assert(ok1);
	auto t0 = std::chrono::steady_clock::now();
	bool ok2 = encoder.encode_nv12(src_nv12.data(), 0.5f, 0.5f, wire);
	auto t1 = std::chrono::steady_clock::now();
	double enc_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
	std::cerr << "[3] timed ok=" << ok2 << " enc_ms=" << enc_ms << "\n";
	assert(ok2);

	// Decode back via PyroWave GPU decoder + RAW Fovea cosine composite
	std::vector<uint8_t> dec_nv12;
	uint16_t fx = 0, fy = 0, fw = 0, fh = 0;
	auto t2 = std::chrono::steady_clock::now();
	bool ok3 = wivrn_win::decode_hybrid_pyrw_frame_nv12(wire.data(), wire.size(), W, H, dec_nv12, &fx, &fy, &fw, &fh);
	auto t3 = std::chrono::steady_clock::now();
	double dec_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();
	std::cerr << "[4] decode ok=" << ok3 << " dec_ms=" << dec_ms << " fw=" << fw << "\n";
	assert(ok3);

	assert(fw == 384 && fh == 384);

	// 1. Assert BIT-EXACT 0-error lossless fovea core (inside 16px feather border)
	uint64_t fovea_diffs = 0;
	for (uint16_t r = 16; r < fh - 16; ++r)
	{
		for (uint16_t c = 16; c < fw - 16; ++c)
		{
			size_t idx = size_t(fy + r) * W + (fx + c);
			if (src_nv12[idx] != dec_nv12[idx])
				++fovea_diffs;
		}
	}
	assert(fovea_diffs == 0);

	// 2. Measure peripheral PSNR (outside fovea)
	double mse = 0.0;
	uint64_t periph_n = 0;
	for (uint32_t y = 0; y < H; y += 4)
	{
		for (uint32_t x = 0; x < W; x += 4)
		{
			if (x >= fx && x < fx + fw && y >= fy && y < fy + fh)
				continue;
			double d = double(src_nv12[size_t(y) * W + x]) - double(dec_nv12[size_t(y) * W + x]);
			mse += d * d;
			++periph_n;
		}
	}
	mse /= double(periph_n);
	double psnr = (mse > 1e-9) ? (10.0 * std::log10((255.0 * 255.0) / mse)) : 99.9;
	double mbps_2eyes_90hz = (double(wire.size()) * 8.0 * 2.0 * 90.0) / 1e6;

	std::cout << "WINDOWS_GPU_PYROWAVE_HYBRID_PASS\n"
	          << "  Resolution:      " << W << "x" << H << " per eye (Steam Frame native)\n"
	          << "  Raw Fovea Rect:  (" << fx << "," << fy << ") " << fw << "x" << fh << " (core diffs=" << fovea_diffs << " -> BIT-EXACT LOSSLESS)\n"
	          << "  Peripheral PSNR: " << psnr << " dB\n"
	          << "  Wire Size/Eye:   " << wire.size() << " bytes (" << mbps_2eyes_90hz << " Mbps total @ 2 eyes 90 Hz)\n"
	          << "  GPU Encode Time: " << enc_ms << " ms\n"
	          << "  GPU Decode Time: " << dec_ms << " ms (incl. cold device init)\n";
	return 0;
}
