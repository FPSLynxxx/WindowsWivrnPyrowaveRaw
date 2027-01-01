#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace wivrn_win
{

inline constexpr const char * kLiveStatsShmName = "Local\\WiVRnPyroWaveStatsV1";

struct LiveStatsData
{
	uint32_t magic = 0x50575354u; // "PWST"
	uint32_t connected = 0;
	uint32_t tcp_only = 1;
	uint32_t eye_width = 2160;
	uint32_t eye_height = 2160;
	uint32_t fovea_raw_size = 384;
	uint32_t fovea_feather = 16;
	uint32_t bytes_left = 0;
	uint32_t bytes_right = 0;
	float fps = 0.0f;
	float encode_ms = 0.0f;
	float present_ms = 0.0f;
	float total_mbps = 0.0f;
	float raw_fovea_mbps = 0.0f;
	float periph_mbps = 0.0f;
	uint64_t frame_count = 0;
	uint64_t last_update_ms = 0;
};

class LiveStatsWriter
{
public:
	LiveStatsWriter()
	{
		map_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LiveStatsData), kLiveStatsShmName);
		if (map_)
		{
			view_ = static_cast<LiveStatsData *>(MapViewOfFile(map_, FILE_MAP_WRITE, 0, 0, sizeof(LiveStatsData)));
			if (view_)
				*view_ = LiveStatsData{};
		}
	}

	~LiveStatsWriter()
	{
		if (view_)
			UnmapViewOfFile(view_);
		if (map_)
			CloseHandle(map_);
	}

	void publish(const LiveStatsData & d)
	{
		if (view_)
			*view_ = d;
	}

private:
	HANDLE map_ = nullptr;
	LiveStatsData * view_ = nullptr;
};

class LiveStatsReader
{
public:
	~LiveStatsReader() { close(); }

	bool read(LiveStatsData & out)
	{
		if (!view_)
		{
			map_ = OpenFileMappingA(FILE_MAP_READ, FALSE, kLiveStatsShmName);
			if (!map_)
				return false;
			view_ = static_cast<const LiveStatsData *>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, sizeof(LiveStatsData)));
			if (!view_)
			{
				CloseHandle(map_);
				map_ = nullptr;
				return false;
			}
		}
		out = *view_;
		return out.magic == 0x50575354u;
	}

	void close()
	{
		if (view_)
		{
			UnmapViewOfFile(view_);
			view_ = nullptr;
		}
		if (map_)
		{
			CloseHandle(map_);
			map_ = nullptr;
		}
	}

private:
	HANDLE map_ = nullptr;
	const LiveStatsData * view_ = nullptr;
};

} // namespace wivrn_win
