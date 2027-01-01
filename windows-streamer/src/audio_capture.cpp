#include "audio_capture.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace wivrn_win
{

namespace
{
inline int16_t float_to_s16(float x)
{
	const float clamped = std::clamp(x, -1.0f, 1.0f);
	return static_cast<int16_t>(clamped * 32767.0f);
}
} // namespace

WasapiLoopbackCapture::~WasapiLoopbackCapture()
{
	stop();
}

uint32_t WasapiLoopbackCapture::default_sample_rate()
{
	uint32_t sr = 48000;
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	IMMDeviceEnumerator * enumerator = nullptr;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                               __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&enumerator))) &&
	    enumerator)
	{
		IMMDevice * device = nullptr;
		if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) && device)
		{
			IAudioClient * client = nullptr;
			if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client))) && client)
			{
				WAVEFORMATEX * wf = nullptr;
				if (SUCCEEDED(client->GetMixFormat(&wf)) && wf)
				{
					if (wf->nSamplesPerSec >= 16000 && wf->nSamplesPerSec <= 192000)
						sr = wf->nSamplesPerSec;
					CoTaskMemFree(wf);
				}
				client->Release();
			}
			device->Release();
		}
		enumerator->Release();
	}
	if (SUCCEEDED(hrInit))
		CoUninitialize();
	return sr;
}

bool WasapiLoopbackCapture::start(PcmCallback cb, uint32_t & out_sample_rate, uint8_t & out_channels)
{
	stop();
	sample_rate_ = default_sample_rate();
	channels_ = 2;
	out_sample_rate = sample_rate_;
	out_channels = channels_;
	running_ = true;
	thread_ = std::thread(&WasapiLoopbackCapture::thread_main, this, std::move(cb));
	return true;
}

void WasapiLoopbackCapture::stop()
{
	running_ = false;
	if (thread_.joinable())
		thread_.join();
}

void WasapiLoopbackCapture::thread_main(PcmCallback cb)
{
	HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	IMMDeviceEnumerator * enumerator = nullptr;
	IMMDevice * device = nullptr;
	IAudioClient * client = nullptr;
	IAudioCaptureClient * capture = nullptr;
	WAVEFORMATEX * wf = nullptr;

	auto cleanup = [&]() {
		if (client)
			client->Stop();
		if (wf)
			CoTaskMemFree(wf);
		if (capture)
			capture->Release();
		if (client)
			client->Release();
		if (device)
			device->Release();
		if (enumerator)
			enumerator->Release();
		if (SUCCEEDED(hrInit))
			CoUninitialize();
	};

	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(&enumerator))) ||
	    !enumerator)
	{
		cleanup();
		return;
	}
	if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) || !device)
	{
		cleanup();
		return;
	}
	if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&client))) || !client)
	{
		cleanup();
		return;
	}
	if (FAILED(client->GetMixFormat(&wf)) || !wf)
	{
		cleanup();
		return;
	}

	// 20 ms buffer in 100-ns units
	const REFERENCE_TIME buf_dur = 20 * 10000;
	if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, buf_dur, 0, wf, nullptr)))
	{
		cleanup();
		return;
	}
	if (FAILED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(&capture))) || !capture)
	{
		cleanup();
		return;
	}
	if (FAILED(client->Start()))
	{
		cleanup();
		return;
	}

	const bool is_float =
	        (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
	        (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->wBitsPerSample == 32);
	const uint32_t src_ch = std::max<uint32_t>(1, wf->nChannels);

	std::vector<int16_t> out_pcm;
	// Chunk to ~240 stereo frames (~5 ms @ 48 kHz = 960 bytes) so each packet fits comfortably in 1 UDP datagram
	constexpr size_t kMaxFramesPerPkt = 240;

	while (running_)
	{
		UINT32 pkt_frames = 0;
		if (FAILED(capture->GetNextPacketSize(&pkt_frames)))
			break;
		if (pkt_frames == 0)
		{
			Sleep(4);
			continue;
		}

		while (running_ && pkt_frames > 0)
		{
			BYTE * data = nullptr;
			UINT32 num_frames = 0;
			DWORD flags = 0;
			if (FAILED(capture->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr)))
				break;

			if (num_frames > 0 && cb)
			{
				const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data;
				size_t offset = 0;
				while (offset < num_frames)
				{
					const size_t chunk = std::min<size_t>(kMaxFramesPerPkt, num_frames - offset);
					out_pcm.resize(chunk * 2);
					if (silent)
					{
						std::memset(out_pcm.data(), 0, chunk * 2 * sizeof(int16_t));
					}
					else if (is_float)
					{
						const float * f = reinterpret_cast<const float *>(data) + offset * src_ch;
						for (size_t i = 0; i < chunk; ++i)
						{
							const float l = f[i * src_ch];
							const float r = (src_ch >= 2) ? f[i * src_ch + 1] : l;
							out_pcm[i * 2 + 0] = float_to_s16(l);
							out_pcm[i * 2 + 1] = float_to_s16(r);
						}
					}
					else if (wf->wBitsPerSample == 16)
					{
						const int16_t * s = reinterpret_cast<const int16_t *>(data) + offset * src_ch;
						for (size_t i = 0; i < chunk; ++i)
						{
							out_pcm[i * 2 + 0] = s[i * src_ch];
							out_pcm[i * 2 + 1] = (src_ch >= 2) ? s[i * src_ch + 1] : s[i * src_ch];
						}
					}
					else
					{
						std::memset(out_pcm.data(), 0, chunk * 2 * sizeof(int16_t));
					}

					cb(std::span<const uint8_t>(
					        reinterpret_cast<const uint8_t *>(out_pcm.data()),
					        out_pcm.size() * sizeof(int16_t)));
					offset += chunk;
				}
			}

			capture->ReleaseBuffer(num_frames);
			if (FAILED(capture->GetNextPacketSize(&pkt_frames)))
				break;
		}
	}

	cleanup();
}

} // namespace wivrn_win
