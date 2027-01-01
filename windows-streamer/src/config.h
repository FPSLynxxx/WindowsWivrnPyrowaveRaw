#pragma once

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>

namespace wivrn_win
{

struct StreamerConfig
{
	uint16_t port = 9757;
	uint32_t eye_width = 2160;
	uint32_t eye_height = 2160;
	float refresh_hz = 90.0f;
	uint32_t bitrate_mbps = 150;      // PyroWave peripheral bitrate (both eyes combined)
	uint16_t fovea_raw_size = 384;    // Lossless RAW NV12 fovea patch per eye (0 = disable)
	uint16_t fovea_feather = 16;      // Cosine feather border width (luma px)
	float cpd_nyquist = 22.0f;        // pyrowave-vr VR CSF Nyquist cycles/deg
	float chroma_cpd_scale = 1.25f;   // pyrowave-vr VR chroma roll-off
	bool tcp_only = false;
};

inline StreamerConfig load_config_file(const std::string & path)
{
	StreamerConfig cfg;
	std::ifstream f(path);
	if (!f.is_open())
		return cfg;

	std::string line;
	auto parse_num = [&](const std::string & key, double & out) -> bool {
		auto pos = line.find("\"" + key + "\"");
		if (pos == std::string::npos)
			return false;
		auto colon = line.find(':', pos);
		if (colon == std::string::npos)
			return false;
		try
		{
			out = std::stod(line.substr(colon + 1));
			return true;
		}
		catch (...)
		{
			return false;
		}
	};

	while (std::getline(f, line))
	{
		double v = 0.0;
		if (parse_num("port", v))
			cfg.port = static_cast<uint16_t>(std::clamp(v, 1024.0, 65535.0));
		else if (parse_num("eye_width", v))
			cfg.eye_width = static_cast<uint32_t>(std::clamp(v, 256.0, 4096.0)) & ~1u;
		else if (parse_num("eye_height", v))
			cfg.eye_height = static_cast<uint32_t>(std::clamp(v, 256.0, 4096.0)) & ~1u;
		else if (parse_num("refresh_hz", v))
			cfg.refresh_hz = static_cast<float>(std::clamp(v, 60.0, 144.0));
		else if (parse_num("bitrate_mbps", v))
			cfg.bitrate_mbps = static_cast<uint32_t>(std::clamp(v, 20.0, 1000.0));
		else if (parse_num("fovea_raw_size", v))
			cfg.fovea_raw_size = static_cast<uint16_t>(std::clamp(v, 0.0, 1024.0)) & ~uint16_t(1);
		else if (parse_num("fovea_feather", v))
			cfg.fovea_feather = static_cast<uint16_t>(std::clamp(v, 0.0, 64.0));
		else if (parse_num("cpd_nyquist", v))
			cfg.cpd_nyquist = static_cast<float>(std::clamp(v, 4.0, 64.0));
		else if (parse_num("chroma_cpd_scale", v))
			cfg.chroma_cpd_scale = static_cast<float>(std::clamp(v, 0.5, 4.0));
		else if (line.find("\"tcp_only\"") != std::string::npos)
			cfg.tcp_only = (line.find("true") != std::string::npos);
	}
	return cfg;
}

} // namespace wivrn_win
