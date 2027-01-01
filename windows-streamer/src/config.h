#pragma once

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>

namespace wivrn_win
{

inline constexpr const char * kVrSettingsSection = "driver_wivrn_pyrowave";

struct StreamerConfig
{
	uint16_t port = 9757;
	int resolution_preset = 0;        // 0=Auto, 1=2160x2160, 2=2880x2304, 3=3520x2816, 4=4224x3392
	uint32_t eye_width = 3520;        // 5:4 aspect matching Vision Pro 2.732:2.192 frustum (~33.5 PPD)
	uint32_t eye_height = 2816;
	float refresh_hz = 90.0f;
	int quality_preset = 1;           // 0=Low Latency, 1=Balanced, 2=Ultra, 3=Custom
	uint32_t bitrate_mbps = 180;      // PyroWave peripheral bitrate (both eyes combined)
	bool fovea_enabled = true;        // Master toggle for lossless RAW fovea
	uint16_t fovea_raw_size = 256;    // Lossless RAW 4:4:4 fovea patch per eye (0 = disable)
	uint16_t fovea_feather = 16;      // Cosine feather border width (luma px)
	float cpd_nyquist = 22.0f;        // pyrowave-vr VR CSF Nyquist cycles/deg
	float chroma_cpd_scale = 1.25f;   // pyrowave-vr VR chroma roll-off
	float ipd_mm = 63.0f;             // User IPD in millimeters
	float fov_deg = 110.0f;           // Symmetric SteamVR capture FOV in degrees
	uint64_t universe_id = 30;        // SteamVR chaperone universe ID
	bool tcp_only = false;            // Default: paced UDP for 90 fps; toggleable to TCP-only
	bool stream_audio = true;         // Live WASAPI loopback audio streaming toggle
	bool stream_mic = true;           // Live headset mic -> Windows virtual mic sink toggle
	bool enable_haptics = true;       // Forward controller haptic vibration to headset
	float haptic_strength = 1.0f;     // Controller haptic amplitude multiplier [0.1..1.5]
	bool auto_bandwidth_guard = true; // Cap peripheral bitrate so total <= max_total_mbps on Wi-Fi
	uint32_t max_total_mbps = 520;    // Max combined Peripheral + RAW Fovea Wi-Fi budget (Mbps)
	bool dynamic_bitrate = true;      // Dynamic Wi-Fi congestion backoff on RTT/feedback spikes
	bool adaptive_prediction = true;  // Adaptive motion-to-photon pose prediction from live RTT
	bool vrcft_passthrough = true;    // Babble-Frame-Runtime OSC relay (UDP 9759->8888) + Eye-Gaze VRCFT bridge
	bool hdr_10bit = false;           // 10-bit HDR input handling (R10G10B10A2)
	bool perf_overlay = false;        // Deprecated
	bool fovea_rgb444 = true;         // True 24-bit raw RGB 4:4:4 fovea (zero chroma subsampling)
	bool fovea_debug_box = false;     // Draw 3px highlight outline around RAW fovea rect in VR
	bool fovea_warp = true;           // Non-linear parafoveal warp (3.4x denser parafovea, matches Steam Frame FFR)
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
			cfg.eye_width = static_cast<uint32_t>(std::clamp(v, 256.0, 5120.0)) & ~1u;
		else if (parse_num("eye_height", v))
			cfg.eye_height = static_cast<uint32_t>(std::clamp(v, 256.0, 5120.0)) & ~1u;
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
		else if (parse_num("ipd_mm", v))
			cfg.ipd_mm = static_cast<float>(std::clamp(v, 50.0, 80.0));
		else if (parse_num("fov_deg", v))
			cfg.fov_deg = static_cast<float>(std::clamp(v, 70.0, 130.0));
		else if (parse_num("universe_id", v))
			cfg.universe_id = static_cast<uint64_t>(std::max(1.0, v));
		else if (line.find("\"tcp_only\"") != std::string::npos)
			cfg.tcp_only = (line.find("true") != std::string::npos);
		else if (line.find("\"perf_overlay\"") != std::string::npos)
			cfg.perf_overlay = (line.find("true") != std::string::npos);
		else if (line.find("\"fovea_rgb444\"") != std::string::npos)
			cfg.fovea_rgb444 = (line.find("true") != std::string::npos);
		else if (line.find("\"fovea_debug_box\"") != std::string::npos)
			cfg.fovea_debug_box = (line.find("true") != std::string::npos);
		else if (line.find("\"fovea_warp\"") != std::string::npos)
			cfg.fovea_warp = (line.find("true") != std::string::npos);
	}
	return cfg;
}

inline bool save_config_file(const std::string & path, const StreamerConfig & cfg)
{
	std::ofstream f(path, std::ios::trunc);
	if (!f.is_open())
		return false;
	f << "{\n"
	  << "  \"port\": " << cfg.port << ",\n"
	  << "  \"eye_width\": " << cfg.eye_width << ",\n"
	  << "  \"eye_height\": " << cfg.eye_height << ",\n"
	  << "  \"refresh_hz\": " << std::fixed << std::setprecision(1) << cfg.refresh_hz << ",\n"
	  << "  \"bitrate_mbps\": " << cfg.bitrate_mbps << ",\n"
	  << "  \"fovea_raw_size\": " << cfg.fovea_raw_size << ",\n"
	  << "  \"fovea_feather\": " << cfg.fovea_feather << ",\n"
	  << "  \"cpd_nyquist\": " << std::fixed << std::setprecision(2) << cfg.cpd_nyquist << ",\n"
	  << "  \"chroma_cpd_scale\": " << std::fixed << std::setprecision(2) << cfg.chroma_cpd_scale << ",\n"
	  << "  \"ipd_mm\": " << std::fixed << std::setprecision(1) << cfg.ipd_mm << ",\n"
	  << "  \"fov_deg\": " << std::fixed << std::setprecision(1) << cfg.fov_deg << ",\n"
	  << "  \"universe_id\": " << cfg.universe_id << ",\n"
	  << "  \"tcp_only\": " << (cfg.tcp_only ? "true" : "false") << ",\n"
	  << "  \"perf_overlay\": " << (cfg.perf_overlay ? "true" : "false") << ",\n"
	  << "  \"fovea_rgb444\": " << (cfg.fovea_rgb444 ? "true" : "false") << ",\n"
	  << "  \"fovea_debug_box\": " << (cfg.fovea_debug_box ? "true" : "false") << ",\n"
	  << "  \"fovea_warp\": " << (cfg.fovea_warp ? "true" : "false") << "\n"
	  << "}\n";
	return true;
}

} // namespace wivrn_win
