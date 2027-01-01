#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <thread>

namespace wivrn_win
{

/// Zero-dependency Windows WASAPI loopback audio capturer.
/// Captures default Windows playback audio (eRender/eConsole) and delivers
/// 16-bit signed interleaved stereo PCM frames (~10 ms chunks) to a callback.
class WasapiLoopbackCapture
{
public:
	using PcmCallback = std::function<void(std::span<const uint8_t> pcm_s16le)>;

	WasapiLoopbackCapture() = default;
	~WasapiLoopbackCapture();

	WasapiLoopbackCapture(const WasapiLoopbackCapture &) = delete;
	WasapiLoopbackCapture & operator=(const WasapiLoopbackCapture &) = delete;

	/// Probes the default playback endpoint sample rate (falls back to 48000 Hz).
	static uint32_t default_sample_rate();

	bool start(PcmCallback cb, uint32_t & out_sample_rate, uint8_t & out_channels);
	void stop();

private:
	void thread_main(PcmCallback cb);

	std::atomic<bool> running_{false};
	std::thread thread_;
	uint32_t sample_rate_ = 48000;
	uint8_t channels_ = 2;
};

} // namespace wivrn_win
