/*
 * Native Windows SteamVR Driver — WiVRn PyroWave VR + Lossless RAW Fovea Streamer
 * Hooks into SteamVR via IVRVirtualDisplay (D3D11 shared texture), encodes both eyes
 * with PyroWave Vulkan compute shaders + 384x384 RAW NV12 fovea patch, and streams
 * over WinSock2 UDP/TCP to the Steam Frame WiVRn client.
 */

#include "config.h"
#include "live_stats.h"
#include "mdns_advertiser.h"
#include "net_transport.h"
#include "pyrowave_hybrid_encoder.h"
#include "vrcft_bridge.h"
#include "wivrn_protocol.h"

#include <openvr_driver.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{

std::string get_config_dir()
{
	char appdata[MAX_PATH]{};
	if (GetEnvironmentVariableA("APPDATA", appdata, MAX_PATH) > 0)
		return std::string(appdata) + "\\WiVRnPyroWave";
	return ".";
}

std::string get_config_path()
{
	return get_config_dir() + "\\config.json";
}

void drv_log(const std::string & msg)
{
	std::ofstream f(get_config_dir() + "\\driver.log", std::ios::app);
	if (f.is_open())
		f << msg << "\n";
}

wivrn_win::StreamerConfig load_steamvr_settings(const wivrn_win::StreamerConfig & fallback)
{
	wivrn_win::StreamerConfig c = fallback;
	auto * s = vr::VRSettings();
	if (!s)
		return c;
	const char * sec = wivrn_win::kVrSettingsSection;
	vr::EVRSettingsError err = vr::VRSettingsError_None;

	auto read_i = [&](const char * k, int32_t def) -> int32_t {
		err = vr::VRSettingsError_None;
		int32_t v = s->GetInt32(sec, k, &err);
		return (err == vr::VRSettingsError_None) ? v : def;
	};
	auto read_f = [&](const char * k, float def) -> float {
		err = vr::VRSettingsError_None;
		float v = s->GetFloat(sec, k, &err);
		return (err == vr::VRSettingsError_None) ? v : def;
	};
	auto read_b = [&](const char * k, bool def) -> bool {
		err = vr::VRSettingsError_None;
		bool v = s->GetBool(sec, k, &err);
		return (err == vr::VRSettingsError_None) ? v : def;
	};

	c.port = static_cast<uint16_t>(std::clamp<int32_t>(read_i("port", c.port), 1024, 65535));
	c.resolution_preset = std::clamp<int32_t>(read_i("resolution_preset", c.resolution_preset), 0, 4);
	c.eye_width = static_cast<uint32_t>(std::clamp<int32_t>(read_i("eye_width", c.eye_width), 256, 5120)) & ~1u;
	c.eye_height = static_cast<uint32_t>(std::clamp<int32_t>(read_i("eye_height", c.eye_height), 256, 5120)) & ~1u;
	if (c.resolution_preset == 1) { c.eye_width = 2160; c.eye_height = 2160; }
	else if (c.resolution_preset == 2) { c.eye_width = 2880; c.eye_height = 2304; }
	else if (c.resolution_preset == 3) { c.eye_width = 3520; c.eye_height = 2816; }
	else if (c.resolution_preset == 4) { c.eye_width = 4224; c.eye_height = 3392; }
	c.refresh_hz = std::clamp(read_f("refresh_hz", c.refresh_hz), 60.0f, 144.0f);
	c.quality_preset = std::clamp<int32_t>(read_i("quality_preset", c.quality_preset), 0, 3);
	c.bitrate_mbps = static_cast<uint32_t>(std::clamp<int32_t>(read_i("bitrate_mbps", c.bitrate_mbps), 20, 1000));
	c.fovea_enabled = read_b("fovea_enabled", c.fovea_enabled);
	c.fovea_raw_size = static_cast<uint16_t>(std::clamp<int32_t>(read_i("fovea_raw_size", c.fovea_raw_size), 0, 1024) & ~1);
	c.fovea_feather = static_cast<uint16_t>(std::clamp<int32_t>(read_i("fovea_feather", c.fovea_feather), 0, 64));
	c.cpd_nyquist = std::clamp(read_f("cpd_nyquist", c.cpd_nyquist), 4.0f, 64.0f);
	c.chroma_cpd_scale = std::clamp(read_f("chroma_cpd_scale", c.chroma_cpd_scale), 0.5f, 4.0f);
	c.ipd_mm = std::clamp(read_f("ipd_mm", c.ipd_mm), 50.0f, 80.0f);
	c.fov_deg = std::clamp(read_f("fov_deg", c.fov_deg), 70.0f, 130.0f);
	c.universe_id = static_cast<uint64_t>(std::max<int32_t>(1, read_i("universe_id", static_cast<int32_t>(c.universe_id))));
	c.tcp_only = read_b("tcp_only", c.tcp_only);
	c.stream_audio = read_b("stream_audio", c.stream_audio);
	c.stream_mic = read_b("stream_mic", c.stream_mic);
	c.enable_haptics = read_b("enable_haptics", c.enable_haptics);
	c.haptic_strength = std::clamp(read_f("haptic_strength", c.haptic_strength), 0.1f, 1.5f);
	c.auto_bandwidth_guard = read_b("auto_bandwidth_guard", c.auto_bandwidth_guard);
	c.max_total_mbps = static_cast<uint32_t>(std::clamp<int32_t>(read_i("max_total_mbps", c.max_total_mbps), 80, 900));
	c.dynamic_bitrate = read_b("dynamic_bitrate", c.dynamic_bitrate);
	c.adaptive_prediction = read_b("adaptive_prediction", c.adaptive_prediction);
	c.vrcft_passthrough = read_b("vrcft_passthrough", c.vrcft_passthrough);
	c.hdr_10bit = read_b("hdr_10bit", c.hdr_10bit);
	c.fovea_rgb444 = read_b("fovea_rgb444", c.fovea_rgb444);
	c.fovea_debug_box = read_b("fovea_debug_box", c.fovea_debug_box);
	c.fovea_warp = read_b("fovea_warp", c.fovea_warp);
	return c;
}

class PyroWaveHmdDriver final : public vr::ITrackedDeviceServerDriver,
                                public vr::IVRDisplayComponent,
                                public vr::IVRVirtualDisplay
{
public:
	PyroWaveHmdDriver(wivrn_win::StreamerConfig cfg, wivrn_win::NetTransport * net, wivrn_win::VrcftOscBridge * vrcft) :
	        cfg_(cfg), net_(net), vrcft_(vrcft)
	{
	}

	~PyroWaveHmdDriver()
	{
		Deactivate();
	}

	vr::EVRInitError Activate(uint32_t unObjectId) override
	{
		object_id_ = unObjectId;
		auto props = vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id_);

		vr::VRProperties()->SetStringProperty(props, vr::Prop_ModelNumber_String, "Steam Frame (WiVRn PyroWave)");
		vr::VRProperties()->SetStringProperty(props, vr::Prop_ManufacturerName_String, "Valve / WiVRn");
		vr::VRProperties()->SetStringProperty(props, vr::Prop_RenderModelName_String, "generic_hmd");
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserIpdMeters_Float, cfg_.ipd_mm / 1000.0f);
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserHeadToEyeDepthMeters_Float, 0.015f);
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_DisplayFrequency_Float, cfg_.refresh_hz);
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_SecondsFromVsyncToPhotons_Float, 0.0f);
		vr::VRProperties()->SetUint64Property(props, vr::Prop_CurrentUniverseId_Uint64, cfg_.universe_id);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_IsOnDesktop_Bool, false);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_DisplayDebugMode_Bool, false);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_ContainsProximitySensor_Bool, true);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_DeviceProvidesBatteryStatus_Bool, true);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_HasDisplayComponent_Bool, true);
		vr::VRDriverInput()->CreateBooleanComponent(props, "/proximity", &proximity_handle_);
		vr::VRDriverInput()->UpdateBooleanComponent(proximity_handle_, true, 0.0);

		// Push exact Vision Pro asymmetric projection bounds to vrserver immediately on Activate
		// OpenVR convention (matching ALVR fov_to_tangents): vTopLeft=(left, down), vBottomRight=(right, up)
		vr::HmdRect2_t left_proj{{-1.73205f, -1.19175f}, {1.00000f, 1.00000f}};
		vr::HmdRect2_t right_proj{{-1.00000f, -1.19175f}, {1.73205f, 1.00000f}};
		vr::VRServerDriverHost()->SetDisplayProjectionRaw(object_id_, left_proj, right_proj);

		drv_log("Activate: HMD activated, universe=30, eye=" + std::to_string(cfg_.eye_width) + "x" + std::to_string(cfg_.eye_height));

		// Create local D3D11 device for opening SteamVR's shared backbuffer handle
		D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
		HRESULT hr = D3D11CreateDevice(
		        nullptr,
		        D3D_DRIVER_TYPE_HARDWARE,
		        nullptr,
		        0,
		        &fl,
		        1,
		        D3D11_SDK_VERSION,
		        &d3d_device_,
		        nullptr,
		        &d3d_ctx_);
		if (FAILED(hr) || !d3d_device_ || !d3d_ctx_)
			return vr::VRInitError_Driver_Failed;

		// Initialize left + right PyroWave + RAW Fovea GPU encoders
		try
		{
			wivrn_win::HybridEncodeParams ep{};
			ep.width = cfg_.eye_width;
			ep.height = cfg_.eye_height;
			ep.target_bitrate_bps = (cfg_.bitrate_mbps * 1'000'000u) / 2u;
			ep.fps = cfg_.refresh_hz;
			ep.fovea_raw_size = cfg_.fovea_raw_size;
			ep.fovea_feather = cfg_.fovea_feather;
			ep.cpd_nyquist = cfg_.cpd_nyquist;
			ep.chroma_cpd_scale = cfg_.chroma_cpd_scale;
			ep.fovea_rgb444 = cfg_.fovea_rgb444;
			ep.fovea_warp = cfg_.fovea_warp;

			enc_left_ = std::make_unique<wivrn_win::PyroWaveHybridEncoder>(ep);
			enc_right_ = std::make_unique<wivrn_win::PyroWaveHybridEncoder>(ep);
			apply_effective_encoder_params(false);
		}
		catch (...)
		{
			Deactivate();
			return vr::VRInitError_Driver_Failed;
		}

		next_vsync_ = std::chrono::steady_clock::now();
		return vr::VRInitError_None;
	}

	void Deactivate() override
	{
		enc_left_.reset();
		enc_right_.reset();
		for (int i = 0; i < 2; ++i)
		{
			if (staging_tex_[i])
			{
				staging_tex_[i]->Release();
				staging_tex_[i] = nullptr;
			}
		}
		if (d3d_ctx_)
		{
			d3d_ctx_->Release();
			d3d_ctx_ = nullptr;
		}
		if (d3d_device_)
		{
			d3d_device_->Release();
			d3d_device_ = nullptr;
		}
		object_id_ = vr::k_unTrackedDeviceIndexInvalid;
	}

	void EnterStandby() override {}

	void * GetComponent(const char * pchComponentNameAndVersion) override
	{
		if (std::strcmp(pchComponentNameAndVersion, vr::IVRDisplayComponent_Version) == 0)
			return static_cast<vr::IVRDisplayComponent *>(this);
		if (std::strcmp(pchComponentNameAndVersion, vr::IVRVirtualDisplay_Version) == 0)
			return static_cast<vr::IVRVirtualDisplay *>(this);
		return nullptr;
	}

	void DebugRequest(const char *, char * pchResponseBuffer, uint32_t unResponseBufferSize) override
	{
		if (unResponseBufferSize > 0)
			pchResponseBuffer[0] = '\0';
	}

	vr::DriverPose_t GetPose() override
	{
		vr::DriverPose_t pose{};
		pose.poseIsValid = true;
		pose.result = vr::TrackingResult_Running_OK;
		pose.deviceIsConnected = true;
		pose.qWorldFromDriverRotation = {1.0, 0.0, 0.0, 0.0};
		pose.qDriverFromHeadRotation = {1.0, 0.0, 0.0, 0.0};

		auto hp = net_ ? net_->latest_pose() : wivrn_win::HeadsetPose{};
		pose.vecPosition[0] = hp.pos[0];
		pose.vecPosition[1] = hp.pos[1];
		pose.vecPosition[2] = hp.pos[2];
		double qw = hp.quat[0], qx = hp.quat[1], qy = hp.quat[2], qz = hp.quat[3];
		double qlen = std::sqrt(qw * qw + qx * qx + qy * qy + qz * qz);
		if (qlen > 1e-4)
		{
			qw /= qlen; qx /= qlen; qy /= qlen; qz /= qlen;
		}
		else
		{
			qw = 1.0; qx = qy = qz = 0.0;
		}
		pose.qRotation = {qw, qx, qy, qz};
		hp.quat[0] = static_cast<float>(qw);
		hp.quat[1] = static_cast<float>(qx);
		hp.quat[2] = static_cast<float>(qy);
		hp.quat[3] = static_cast<float>(qz);
		{
			std::lock_guard<std::mutex> lk(submitted_pose_mtx_);
			submitted_pose_ = hp;
			has_submitted_pose_ = true;
		}
		return pose;
	}

	void apply_effective_encoder_params(bool wivrn_mode)
	{
		uint32_t eff_mbps = cfg_.bitrate_mbps;
		uint16_t eff_fovea = cfg_.fovea_raw_size;
		if (cfg_.quality_preset == 0) { eff_mbps = 100; eff_fovea = 128; }
		else if (cfg_.quality_preset == 1) { eff_mbps = 120; eff_fovea = 192; }
		else if (cfg_.quality_preset == 2) { eff_mbps = 220; eff_fovea = 256; }

		uint16_t eff_feather = cfg_.fovea_feather;
		float eff_cpd = cfg_.cpd_nyquist;
		float eff_chroma = cfg_.chroma_cpd_scale;
		// Both Apple Vision Pro (Metal shader) and Steam Frame (Vulkan reprojection.glsl + async decode worker)
		// now unwarp on the GPU in ~0.1-0.2 ms with zero network_thread blocking.
		bool eff_rgb444 = cfg_.fovea_rgb444;
		bool eff_warp = cfg_.fovea_warp;

		if (wivrn_mode && net_)
		{
			const auto wi = net_->wivrn_info();
			if (cfg_.quality_preset == 3 && wi.fovea_raw_size <= 1024)
				eff_fovea = wi.fovea_raw_size;
			if (wi.fovea_feather <= 64)
				eff_feather = wi.fovea_feather;
			if (wi.cpd_nyquist >= 4.0f && wi.cpd_nyquist <= 64.0f)
				eff_cpd = wi.cpd_nyquist;
			if (wi.chroma_cpd_scale >= 0.5f && wi.chroma_cpd_scale <= 4.0f)
				eff_chroma = wi.chroma_cpd_scale;
			if (cfg_.dynamic_bitrate)
				eff_mbps = std::max<uint32_t>(30u, static_cast<uint32_t>(float(eff_mbps) * net_->congestion_scale()));
		}
		if (!cfg_.fovea_enabled)
			eff_fovea = 0;

		// Auto Wi-Fi Bandwidth Guard: keep Peripheral + RAW Fovea <= max_total_mbps to avoid UDP burst drops
		if (cfg_.auto_bandwidth_guard && eff_fovea > 0)
		{
			const double bpp = eff_rgb444 ? 3.0 : 1.5;
			const double hz = std::max(30.0, double(cfg_.refresh_hz));
			const double max_raw_mbps = std::max(40.0, double(cfg_.max_total_mbps) * 0.65);
			while (eff_fovea > 96)
			{
				const double raw_mbps = (double(eff_fovea) * eff_fovea * bpp * 2.0 * 8.0 * hz) / 1e6;
				if (raw_mbps <= max_raw_mbps)
					break;
				eff_fovea = static_cast<uint16_t>(eff_fovea - 16);
			}
			const double raw_mbps = (double(eff_fovea) * eff_fovea * bpp * 2.0 * 8.0 * hz) / 1e6;
			const double max_periph = std::max(40.0, double(cfg_.max_total_mbps) - raw_mbps);
			if (eff_mbps > static_cast<uint32_t>(max_periph))
				eff_mbps = static_cast<uint32_t>(max_periph);
		}

		eff_fovea_size_ = eff_fovea;
		eff_rgb444_ = eff_rgb444;
		const uint32_t per_eye_bps = (eff_mbps * 1'000'000u) / 2u;
		if (enc_left_)
			enc_left_->update_runtime_params(per_eye_bps, eff_fovea, eff_feather, eff_cpd, eff_chroma, eff_rgb444, eff_warp);
		if (enc_right_)
			enc_right_->update_runtime_params(per_eye_bps, eff_fovea, eff_feather, eff_cpd, eff_chroma, eff_rgb444, eff_warp);
	}

	bool haptics_enabled() const { return cfg_.enable_haptics; }
	float haptic_strength() const { return cfg_.haptic_strength; }

	void RunFrame()
	{
		if (object_id_ != vr::k_unTrackedDeviceIndexInvalid)
		{
			vr::VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, GetPose(), sizeof(vr::DriverPose_t));
			if (proximity_handle_ != vr::k_ulInvalidInputComponentHandle)
				vr::VRDriverInput()->UpdateBooleanComponent(proximity_handle_, net_ ? net_->user_present() : true, 0.0);

			// Auto-switch per-headset profile when a stock WiVRn client (Steam Frame) connects/disconnects
			const bool wivrn_mode = (net_ && net_->is_wivrn_client());
			if (wivrn_mode != last_wivrn_mode_)
			{
				last_wivrn_mode_ = wivrn_mode;
				apply_effective_encoder_params(wivrn_mode);
				drv_log(std::string("ClientProfile: ") +
				        (wivrn_mode ? "Steam Frame / WiVRn" : "VisionPro") +
				        " (fovea=" + std::to_string(eff_fovea_size_) +
				        (eff_rgb444_ ? " RGB444" : " NV12") +
				        ", maxTotal=" + std::to_string(cfg_.max_total_mbps) + " Mbps)");
			}

			// Publish 1-line live telemetry into native SteamVR Settings -> PyroWave VR tab every 1s
			const auto now_tel = std::chrono::steady_clock::now();
			if (now_tel - last_status_push_ >= std::chrono::seconds(1))
			{
				last_status_push_ = now_tel;
				if (auto * s = vr::VRSettings())
				{
					char buf[256]{};
					if (net_ && net_->is_connected())
					{
						const std::string ip = net_->peer_ip_string();
						std::string name = "Apple Vision Pro";
						if (net_->is_wivrn_client())
						{
							const auto wi = net_->wivrn_info();
							name = wi.system_name.empty() ? "Steam Frame / WiVRn" : wi.system_name;
						}
						std::snprintf(buf, sizeof(buf),
						              "Connected: %s (%s) | %.1f FPS | %.1f ms enc | %.0f Mbps (%.0f Periph / %.0f RAW)",
						              name.c_str(), ip.c_str(), ema_fps_, ema_enc_ms_,
						              last_total_mbps_, last_periph_mbps_, last_raw_mbps_);
					}
					else
					{
						std::snprintf(buf, sizeof(buf),
						              "Waiting for headset on TCP/UDP :%u (mDNS _wivrn._tcp active)",
						              static_cast<unsigned>(cfg_.port));
					}
					s->SetString(wivrn_win::kVrSettingsSection, "live_status", buf);
				}

				// Adaptive Motion Prediction: tune SecondsFromVsyncToPhotons from live RTT + encode ms
				if (net_ && net_->is_connected() && net_->is_wivrn_client() && cfg_.adaptive_prediction)
				{
					const float pred_s = std::clamp((net_->rtt_ms() * 0.5f + ema_enc_ms_ + 4.0f) / 1000.0f, 0.005f, 0.045f);
					if (std::abs(pred_s - last_pred_s_) > 0.001f)
					{
						last_pred_s_ = pred_s;
						auto props = vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id_);
						vr::VRProperties()->SetFloatProperty(props, vr::Prop_SecondsFromVsyncToPhotons_Float, pred_s);
					}
				}
				else if (last_pred_s_ > 0.0005f)
				{
					last_pred_s_ = 0.0f;
					auto props = vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id_);
					vr::VRProperties()->SetFloatProperty(props, vr::Prop_SecondsFromVsyncToPhotons_Float, 0.0f);
				}

				// Dynamic Wi-Fi congestion control live update
				if (net_ && net_->is_wivrn_client() && cfg_.dynamic_bitrate)
				{
					const float sc = net_->congestion_scale();
					if (std::abs(sc - last_congestion_scale_) > 0.03f)
					{
						last_congestion_scale_ = sc;
						apply_effective_encoder_params(true);
					}
				}
			}

			// Hot-reload live PyroWave / RAW Fovea / Audio / Haptics settings from SteamVR VRSettings every ~0.5s
			const auto now = std::chrono::steady_clock::now();
			if (now - last_settings_poll_ >= std::chrono::milliseconds(500))
			{
				last_settings_poll_ = now;
				auto next = load_steamvr_settings(cfg_);
				const bool preset_changed = (next.quality_preset != cfg_.quality_preset);
				const bool manual_slider_changed =
				        (next.bitrate_mbps != cfg_.bitrate_mbps) ||
				        (next.fovea_raw_size != cfg_.fovea_raw_size);
				const bool enc_changed =
				        preset_changed ||
				        manual_slider_changed ||
				        next.fovea_enabled != cfg_.fovea_enabled ||
				        next.fovea_feather != cfg_.fovea_feather ||
				        next.fovea_rgb444 != cfg_.fovea_rgb444 ||
				        next.fovea_warp != cfg_.fovea_warp ||
				        next.auto_bandwidth_guard != cfg_.auto_bandwidth_guard ||
				        next.max_total_mbps != cfg_.max_total_mbps ||
				        std::abs(next.cpd_nyquist - cfg_.cpd_nyquist) > 1e-3f ||
				        std::abs(next.chroma_cpd_scale - cfg_.chroma_cpd_scale) > 1e-3f;
				if (enc_changed)
				{
					cfg_.quality_preset = next.quality_preset;
					cfg_.bitrate_mbps = next.bitrate_mbps;
					cfg_.fovea_enabled = next.fovea_enabled;
					cfg_.fovea_raw_size = next.fovea_raw_size;
					cfg_.fovea_feather = next.fovea_feather;
					cfg_.fovea_rgb444 = next.fovea_rgb444;
					cfg_.fovea_warp = next.fovea_warp;
					cfg_.auto_bandwidth_guard = next.auto_bandwidth_guard;
					cfg_.max_total_mbps = next.max_total_mbps;
					cfg_.cpd_nyquist = next.cpd_nyquist;
					cfg_.chroma_cpd_scale = next.chroma_cpd_scale;

					// Sync preset <-> sliders bidirectionally so sliders always reflect live values
					if (preset_changed && cfg_.quality_preset != 3)
					{
						if (cfg_.quality_preset == 0) { cfg_.bitrate_mbps = 100; cfg_.fovea_raw_size = 128; }
						else if (cfg_.quality_preset == 1) { cfg_.bitrate_mbps = 120; cfg_.fovea_raw_size = 192; }
						else if (cfg_.quality_preset == 2) { cfg_.bitrate_mbps = 220; cfg_.fovea_raw_size = 256; }
						if (auto * s = vr::VRSettings())
						{
							s->SetInt32(wivrn_win::kVrSettingsSection, "bitrate_mbps", static_cast<int32_t>(cfg_.bitrate_mbps));
							s->SetInt32(wivrn_win::kVrSettingsSection, "fovea_raw_size", static_cast<int32_t>(cfg_.fovea_raw_size));
						}
					}
					else if (!preset_changed && manual_slider_changed && cfg_.quality_preset != 3)
					{
						cfg_.quality_preset = 3;
						if (auto * s = vr::VRSettings())
							s->SetInt32(wivrn_win::kVrSettingsSection, "quality_preset", 3);
					}

					apply_effective_encoder_params(last_wivrn_mode_);
					drv_log("HotReload: preset=" + std::to_string(cfg_.quality_preset) +
					        " bitrate=" + std::to_string(cfg_.bitrate_mbps) + "Mbps" +
					        " fovea=" + std::to_string(eff_fovea_size_) + "px rgb444=" + (eff_rgb444_ ? "1" : "0"));
				}
				if (next.stream_audio != cfg_.stream_audio)
				{
					cfg_.stream_audio = next.stream_audio;
					if (net_)
						net_->set_audio_enabled(cfg_.stream_audio);
				}
				if (next.stream_mic != cfg_.stream_mic)
				{
					cfg_.stream_mic = next.stream_mic;
					if (net_)
						net_->set_mic_enabled(cfg_.stream_mic);
				}
				cfg_.dynamic_bitrate = next.dynamic_bitrate;
				cfg_.adaptive_prediction = next.adaptive_prediction;
				if (next.vrcft_passthrough != cfg_.vrcft_passthrough)
				{
					cfg_.vrcft_passthrough = next.vrcft_passthrough;
					if (vrcft_)
						vrcft_->set_enabled(cfg_.vrcft_passthrough);
				}
				cfg_.hdr_10bit = next.hdr_10bit;
				cfg_.enable_haptics = next.enable_haptics;
				cfg_.haptic_strength = next.haptic_strength;
				if (std::abs(next.ipd_mm - cfg_.ipd_mm) > 1e-3f)
				{
					cfg_.ipd_mm = next.ipd_mm;
					auto props = vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id_);
					vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserIpdMeters_Float, cfg_.ipd_mm / 1000.0f);
					// Force SetDisplayEyeToHead to re-apply strictly after Prop_UserIpdMeters_Float
					has_last_eye_local_ = false;
				}
				if (std::abs(next.fov_deg - cfg_.fov_deg) > 1e-3f)
				{
					cfg_.fov_deg = next.fov_deg;
				}
				cfg_.fovea_debug_box = next.fovea_debug_box;
			}

			// Auto-sync live Headset IPD, Asymmetric FOV, Refresh Rate (Hz), Battery, and Eye Gaze
			if (net_ && net_->is_connected())
			{
				const auto hp = net_->latest_pose();
				auto props = vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id_);
				if (vrcft_ && cfg_.vrcft_passthrough && net_->has_eye_gaze())
					vrcft_->emit_eye_gaze(hp.gaze_left[0], hp.gaze_left[1], hp.gaze_right[0], hp.gaze_right[1]);
				bool ipd_updated = false;
				if (hp.ipd_meters > 0.045f && hp.ipd_meters < 0.085f && std::abs(hp.ipd_meters - last_client_ipd_) > 0.0005f)
				{
					last_client_ipd_ = hp.ipd_meters;
					vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserIpdMeters_Float, hp.ipd_meters);
					ipd_updated = true;
					drv_log("AutoSync IPD: " + std::to_string(hp.ipd_meters * 1000.0f) + " mm");
				}
				// Auto-sync exact per-eye asymmetric FOV tangents into SteamVR projection
				if (hp.eye_tangents[0][0] > 0.1f && hp.eye_tangents[1][0] > 0.1f)
				{
					bool fov_changed = false;
					for (int e = 0; e < 2; ++e)
						for (int k = 0; k < 4; ++k)
							if (std::abs(hp.eye_tangents[e][k] - last_fov_tangents_[e][k]) > 0.002f)
								fov_changed = true;
					if (fov_changed)
					{
						std::memcpy(last_fov_tangents_, hp.eye_tangents, sizeof(last_fov_tangents_));
						vr::HmdRect2_t left_proj{{-hp.eye_tangents[0][0], -hp.eye_tangents[0][3]}, {hp.eye_tangents[0][1], hp.eye_tangents[0][2]}};
						vr::HmdRect2_t right_proj{{-hp.eye_tangents[1][0], -hp.eye_tangents[1][3]}, {hp.eye_tangents[1][1], hp.eye_tangents[1][2]}};
						vr::VRServerDriverHost()->SetDisplayProjectionRaw(object_id_, left_proj, right_proj);
						drv_log("AutoSync FOV: L=[" + std::to_string(hp.eye_tangents[0][0]) + "," + std::to_string(hp.eye_tangents[0][1]) +
						        "," + std::to_string(hp.eye_tangents[0][2]) + "," + std::to_string(hp.eye_tangents[0][3]) + "]");
					}
				}
				// Auto-sync exact per-eye EyeToHead 3x4 transforms (IPD + 3D offset + lens canting quaternion)
				// Strictly after Prop_UserIpdMeters_Float so SteamVR cannot overwrite canted eyeToHead with parallel +/-IPD/2.
				{
					const auto eL = net_->eye_local_pose(0);
					const auto eR = net_->eye_local_pose(1);
					if (eL.valid && eR.valid)
					{
						bool e2h_changed = !has_last_eye_local_ || ipd_updated;
						if (!e2h_changed)
						{
							for (int i = 0; i < 3; ++i)
								if (std::abs(eL.pos[i] - last_eye_local_[0].pos[i]) > 0.0005f ||
								    std::abs(eR.pos[i] - last_eye_local_[1].pos[i]) > 0.0005f)
									e2h_changed = true;
							for (int i = 0; i < 4; ++i)
								if (std::abs(eL.quat[i] - last_eye_local_[0].quat[i]) > 0.0005f ||
								    std::abs(eR.quat[i] - last_eye_local_[1].quat[i]) > 0.0005f)
									e2h_changed = true;
						}
						if (e2h_changed)
						{
							has_last_eye_local_ = true;
							last_eye_local_[0] = eL;
							last_eye_local_[1] = eR;
							auto to_m34 = [](const wivrn_win::EyeLocalPose & ep) -> vr::HmdMatrix34_t {
								float x = ep.quat[0], y = ep.quat[1], z = ep.quat[2], w = ep.quat[3];
								const float len = std::sqrt(x * x + y * y + z * z + w * w);
								if (len > 1e-5f) { x /= len; y /= len; z /= len; w /= len; }
								else { x = y = z = 0.0f; w = 1.0f; }
								const float xx = x * x, yy = y * y, zz = z * z;
								const float xy = x * y, xz = x * z, yz = y * z;
								const float wx = w * x, wy = w * y, wz = w * z;
								vr::HmdMatrix34_t m{};
								m.m[0][0] = 1.0f - 2.0f * (yy + zz); m.m[0][1] = 2.0f * (xy - wz);        m.m[0][2] = 2.0f * (xz + wy);        m.m[0][3] = ep.pos[0];
								m.m[1][0] = 2.0f * (xy + wz);        m.m[1][1] = 1.0f - 2.0f * (xx + zz); m.m[1][2] = 2.0f * (yz - wx);        m.m[1][3] = ep.pos[1];
								m.m[2][0] = 2.0f * (xz - wy);        m.m[2][1] = 2.0f * (yz + wx);        m.m[2][2] = 1.0f - 2.0f * (xx + yy); m.m[2][3] = ep.pos[2];
								return m;
							};
							if (std::isfinite(eL.pos[2]))
								vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserHeadToEyeDepthMeters_Float, -eL.pos[2]);
							vr::VRServerDriverHost()->SetDisplayEyeToHead(object_id_, to_m34(eL), to_m34(eR));
							drv_log("AutoSync EyeToHead: Lpos=[" + std::to_string(eL.pos[0]) + "," + std::to_string(eL.pos[1]) + "," + std::to_string(eL.pos[2]) +
							        "] Lq=[" + std::to_string(eL.quat[0]) + "," + std::to_string(eL.quat[1]) + "," + std::to_string(eL.quat[2]) + "," + std::to_string(eL.quat[3]) +
							        "] Rq=[" + std::to_string(eR.quat[0]) + "," + std::to_string(eR.quat[1]) + "," + std::to_string(eR.quat[2]) + "," + std::to_string(eR.quat[3]) + "]");
						}
					}
				}
				// Auto-sync Refresh Rate (Hz) from headset
				const float live_hz = net_->live_refresh_hz();
				if (live_hz > 30.0f && live_hz <= 240.0f && std::abs(live_hz - cfg_.refresh_hz) > 0.5f)
				{
					cfg_.refresh_hz = live_hz;
					vr::VRProperties()->SetFloatProperty(props, vr::Prop_DisplayFrequency_Float, live_hz);
					if (auto * s = vr::VRSettings())
						s->SetFloat(wivrn_win::kVrSettingsSection, "refresh_hz", live_hz);
					apply_effective_encoder_params(last_wivrn_mode_);
					drv_log("AutoSync RefreshRate: " + std::to_string(live_hz) + " Hz");
				}
				// Auto-sync HMD battery percentage & charging indicator
				const auto bat = net_->battery(0);
				if (bat.valid && (std::abs(bat.charge - last_hmd_bat_) > 0.01f || bat.charging != last_hmd_charging_))
				{
					last_hmd_bat_ = bat.charge;
					last_hmd_charging_ = bat.charging;
					vr::VRProperties()->SetFloatProperty(props, vr::Prop_DeviceBatteryPercentage_Float, bat.charge);
					vr::VRProperties()->SetBoolProperty(props, vr::Prop_DeviceIsCharging_Bool, bat.charging);
				}
			}
		}
	}

	// ── IVRDisplayComponent ──────────────────────────────────────────────────
	void GetWindowBounds(int32_t * pnX, int32_t * pnY, uint32_t * pnWidth, uint32_t * pnHeight) override
	{
		*pnX = 0;
		*pnY = 0;
		*pnWidth = cfg_.eye_width * 2;
		*pnHeight = cfg_.eye_height;
	}

	bool IsDisplayOnDesktop() override { return false; }
	bool IsDisplayRealDisplay() override { return false; }

	void GetRecommendedRenderTargetSize(uint32_t * pnWidth, uint32_t * pnHeight) override
	{
		*pnWidth = cfg_.eye_width;
		*pnHeight = cfg_.eye_height;
	}

	void GetEyeOutputViewport(vr::EVREye eEye, uint32_t * pnX, uint32_t * pnY, uint32_t * pnWidth, uint32_t * pnHeight) override
	{
		*pnY = 0;
		*pnWidth = cfg_.eye_width;
		*pnHeight = cfg_.eye_height;
		*pnX = (eEye == vr::Eye_Left) ? 0 : cfg_.eye_width;
	}

	void GetProjectionRaw(vr::EVREye eEye, float * pfLeft, float * pfRight, float * pfTop, float * pfBottom) override
	{
		// OpenVR convention (matching ALVR): pfLeft=-tanL, pfRight=+tanR, pfTop=-tanB, pfBottom=+tanT
		if (net_ && net_->is_connected())
		{
			const auto hp = net_->latest_pose();
			const int idx = (eEye == vr::Eye_Left) ? 0 : 1;
			if (hp.eye_tangents[idx][0] > 0.1f && hp.eye_tangents[idx][1] > 0.1f &&
			    hp.eye_tangents[idx][2] > 0.1f && hp.eye_tangents[idx][3] > 0.1f)
			{
				*pfLeft = -hp.eye_tangents[idx][0];
				*pfRight = hp.eye_tangents[idx][1];
				*pfTop = -hp.eye_tangents[idx][3];
				*pfBottom = hp.eye_tangents[idx][2];
				return;
			}
		}
		if (eEye == vr::Eye_Left)
		{
			*pfLeft = -1.73205f;
			*pfRight = 1.00000f;
		}
		else
		{
			*pfLeft = -1.00000f;
			*pfRight = 1.73205f;
		}
		*pfTop = -1.19175f;
		*pfBottom = 1.00000f;
	}

	vr::DistortionCoordinates_t ComputeDistortion(vr::EVREye, float fU, float fV) override
	{
		return {{fU, fV}, {fU, fV}, {fU, fV}};
	}

	bool ComputeInverseDistortion(vr::HmdVector2_t * pResult, vr::EVREye, uint32_t, float fU, float fV) override
	{
		if (pResult)
		{
			pResult->v[0] = fU;
			pResult->v[1] = fV;
		}
		return true;
	}

	// ── IVRVirtualDisplay ────────────────────────────────────────────────────
	void Present(const vr::PresentInfo_t * pPresentInfo, uint32_t) override
	{
		if (!pPresentInfo || !d3d_device_ || !d3d_ctx_ || !enc_left_ || !enc_right_)
			return;
		if (!net_ || !net_->is_connected())
			return;

		ID3D11Texture2D * shared_tex = nullptr;
		HANDLE h = reinterpret_cast<HANDLE>(pPresentInfo->backbufferTextureHandle);
		HRESULT hr = d3d_device_->OpenSharedResource(h, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&shared_tex));
		if (FAILED(hr) || !shared_tex)
		{
			ID3D11Device1 * dev1 = nullptr;
			if (SUCCEEDED(d3d_device_->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void **>(&dev1))) && dev1)
			{
				hr = dev1->OpenSharedResource1(h, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&shared_tex));
				dev1->Release();
			}
		}
		if (FAILED(hr) || !shared_tex)
		{
			if (present_err_logged_ < 5)
			{
				++present_err_logged_;
				drv_log("Present: OpenSharedResource/1 failed hr=" + std::to_string(static_cast<long>(hr)));
			}
			return;
		}

		IDXGIKeyedMutex * km = nullptr;
		bool km_locked = false;
		if (SUCCEEDED(shared_tex->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void **>(&km))) && km)
		{
			km_locked = SUCCEEDED(km->AcquireSync(0, 10));
		}

		D3D11_TEXTURE2D_DESC desc{};
		shared_tex->GetDesc(&desc);

		if (!staging_tex_[0] || staging_w_ != desc.Width || staging_h_ != desc.Height || staging_fmt_ != desc.Format)
		{
			for (int i = 0; i < 2; ++i)
			{
				if (staging_tex_[i])
				{
					staging_tex_[i]->Release();
					staging_tex_[i] = nullptr;
				}
			}
			D3D11_TEXTURE2D_DESC sdesc = desc;
			sdesc.Usage = D3D11_USAGE_STAGING;
			sdesc.BindFlags = 0;
			sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			sdesc.MiscFlags = 0;
			if (SUCCEEDED(d3d_device_->CreateTexture2D(&sdesc, nullptr, &staging_tex_[0])) &&
			    SUCCEEDED(d3d_device_->CreateTexture2D(&sdesc, nullptr, &staging_tex_[1])))
			{
				staging_w_ = desc.Width;
				staging_h_ = desc.Height;
				staging_fmt_ = desc.Format;
				staging_idx_ = 0;
				drv_log("Present: double-buffered async staging ring created " + std::to_string(desc.Width) + "x" +
				        std::to_string(desc.Height) + " fmt=" + std::to_string(static_cast<int>(desc.Format)));
			}
		}

		ID3D11Texture2D * cur_staging = staging_tex_[staging_idx_ & 1];
		staging_idx_ ^= 1;
		if (cur_staging && desc.Width >= cfg_.eye_width * 2 && desc.Height >= cfg_.eye_height)
		{
			d3d_ctx_->CopyResource(cur_staging, shared_tex);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(d3d_ctx_->Map(cur_staging, 0, D3D11_MAP_READ, 0, &mapped)))
			{
				const auto t_present_start = std::chrono::steady_clock::now();
				const bool is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
				                      desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
				const bool is_r10g10b10a2 = (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
				// Freeze the exact pose SteamVR rendered with + one shared display_time across BOTH eyes
				wivrn_win::HeadsetPose rendered_pose{};
				{
					std::lock_guard<std::mutex> lk(submitted_pose_mtx_);
					rendered_pose = has_submitted_pose_ ? submitted_pose_ : net_->latest_pose();
				}
				const int64_t frame_display_time_ns = net_->predict_display_time_ns();
				const uint64_t fid = frame_counter_++;
				const uint8_t * base = static_cast<const uint8_t *>(mapped.pData);
				uint32_t row_pitch = mapped.RowPitch;

				// 10-bit HDR swapchain unpacking (R10G10B10A2 -> dithered 8-bit RGBA) when SteamVR submits 10-bit
				if (is_r10g10b10a2)
				{
					const size_t full_w = size_t(cfg_.eye_width) * 2;
					const size_t full_h = size_t(cfg_.eye_height);
					hdr_unpack_buf_.resize(full_w * full_h * 4);
					for (size_t y = 0; y < full_h; ++y)
					{
						const auto * src32 = reinterpret_cast<const uint32_t *>(base + y * mapped.RowPitch);
						uint8_t * dst = hdr_unpack_buf_.data() + y * full_w * 4;
						for (size_t x = 0; x < full_w; ++x)
						{
							const uint32_t p = src32[x];
							const uint32_t d = static_cast<uint32_t>(((x ^ y) & 1u) + ((y & 1u) << 1));
							dst[x * 4 + 0] = static_cast<uint8_t>(std::min<uint32_t>(255u, ((p & 0x3FFu) + d) >> 2));
							dst[x * 4 + 1] = static_cast<uint8_t>(std::min<uint32_t>(255u, (((p >> 10) & 0x3FFu) + d) >> 2));
							dst[x * 4 + 2] = static_cast<uint8_t>(std::min<uint32_t>(255u, (((p >> 20) & 0x3FFu) + d) >> 2));
							dst[x * 4 + 3] = 255u;
						}
					}
					base = hdr_unpack_buf_.data();
					row_pitch = static_cast<uint32_t>(full_w * 4);
				}

				const auto t_enc0 = std::chrono::steady_clock::now();
				const bool has_native_fov =
				        (rendered_pose.eye_tangents[0][0] > 0.1f && rendered_pose.eye_tangents[1][0] > 0.1f);
				uint16_t frame_flags = has_native_fov ? wivrn_win::PYROWAVE_FLAG_NATIVE_FOV : 0u;
				if (cfg_.fovea_debug_box)
					frame_flags |= wivrn_win::PYROWAVE_FLAG_FOVEA_DEBUG_BOX;

				// Place fovea at the exact optical axis when no live eye gaze is available
				float gLU = rendered_pose.gaze_left[0], gLV = rendered_pose.gaze_left[1];
				float gRU = rendered_pose.gaze_right[0], gRV = rendered_pose.gaze_right[1];
				if (!net_->has_eye_gaze())
				{
					const float lL = has_native_fov ? rendered_pose.eye_tangents[0][0] : 1.73205f;
					const float lR = has_native_fov ? rendered_pose.eye_tangents[0][1] : 1.00000f;
					const float lT = has_native_fov ? rendered_pose.eye_tangents[0][2] : 1.00000f;
					const float lB = has_native_fov ? rendered_pose.eye_tangents[0][3] : 1.19175f;
					gLU = lL / std::max(lL + lR, 0.1f);
					gLV = lT / std::max(lT + lB, 0.1f);

					const float rL = has_native_fov ? rendered_pose.eye_tangents[1][0] : 1.00000f;
					const float rR = has_native_fov ? rendered_pose.eye_tangents[1][1] : 1.73205f;
					const float rT = has_native_fov ? rendered_pose.eye_tangents[1][2] : 1.00000f;
					const float rB = has_native_fov ? rendered_pose.eye_tangents[1][3] : 1.19175f;
					gRU = rL / std::max(rL + rR, 0.1f);
					gRV = rT / std::max(rT + rB, 0.1f);
				}

				// Encode & transmit Left & Right eyes using the exact frozen pose SteamVR rendered with
				float frame_quat[4] = {rendered_pose.quat[0], rendered_pose.quat[1], rendered_pose.quat[2], rendered_pose.quat[3]};
				auto futR = std::async(std::launch::async, [&]() {
					return enc_right_->encode_rgba(
					        base + size_t(cfg_.eye_width) * 4,
					        row_pitch,
					        is_bgra,
					        gRU,
					        gRV,
					        wire_right_,
					        frame_flags,
					        frame_quat);
				});
				bool okL = enc_left_->encode_rgba(
				        base, row_pitch, is_bgra, gLU, gLV, wire_left_, frame_flags, frame_quat);
				if (okL)
					net_->send_frame(0, fid, wire_left_, rendered_pose, frame_display_time_ns);
				bool okR = futR.get();
				if (okR)
					net_->send_frame(1, fid, wire_right_, rendered_pose, frame_display_time_ns);
				const auto t_enc1 = std::chrono::steady_clock::now();

				// Publish live telemetry to shared memory for the VR Performance Overlay HUD
				const double enc_ms = std::chrono::duration<double, std::milli>(t_enc1 - t_enc0).count();
				const double dt_s = (last_present_tp_.time_since_epoch().count() > 0)
				                            ? std::chrono::duration<double>(t_enc1 - last_present_tp_).count()
				                            : (1.0 / std::max(30.0f, cfg_.refresh_hz));
				last_present_tp_ = t_enc1;
				const float inst_fps = (dt_s > 1e-4) ? static_cast<float>(1.0 / dt_s) : cfg_.refresh_hz;
				ema_fps_ = (ema_fps_ < 1.0f) ? inst_fps : (ema_fps_ * 0.9f + inst_fps * 0.1f);
				ema_enc_ms_ = (ema_enc_ms_ < 0.01f) ? float(enc_ms) : (ema_enc_ms_ * 0.85f + float(enc_ms) * 0.15f);
				const float pres_ms = static_cast<float>(std::chrono::duration<double, std::milli>(t_enc1 - t_present_start).count());
				ema_pres_ms_ = (ema_pres_ms_ < 0.01f) ? pres_ms : (ema_pres_ms_ * 0.85f + pres_ms * 0.15f);

				const double total_bytes = double(wire_left_.size() + wire_right_.size());
				const double bpp = eff_rgb444_ ? 3.0 : 1.5;
				const double raw_bytes = (eff_fovea_size_ > 0) ? (double(eff_fovea_size_) * eff_fovea_size_ * bpp * 2.0) : 0.0;
				const double total_mbps = (total_bytes * 8.0 * ema_fps_) / 1e6;
				const double raw_mbps = (raw_bytes * 8.0 * ema_fps_) / 1e6;
				last_total_mbps_ = static_cast<float>(total_mbps);
				last_raw_mbps_ = static_cast<float>(raw_mbps);
				last_periph_mbps_ = static_cast<float>(std::max(0.0, total_mbps - raw_mbps));

				wivrn_win::LiveStatsData st{};
				st.connected = net_->is_connected() ? 1u : 0u;
				st.tcp_only = cfg_.tcp_only ? 1u : 0u;
				st.eye_width = cfg_.eye_width;
				st.eye_height = cfg_.eye_height;
				st.fovea_raw_size = cfg_.fovea_raw_size;
				st.fovea_feather = cfg_.fovea_feather;
				st.bytes_left = static_cast<uint32_t>(wire_left_.size());
				st.bytes_right = static_cast<uint32_t>(wire_right_.size());
				st.fps = ema_fps_;
				st.encode_ms = ema_enc_ms_;
				st.present_ms = ema_pres_ms_;
				st.total_mbps = static_cast<float>(total_mbps);
				st.raw_fovea_mbps = static_cast<float>(raw_mbps);
				st.periph_mbps = static_cast<float>(std::max(0.0, total_mbps - raw_mbps));
				st.frame_count = fid + 1;
				st.last_update_ms = GetTickCount64();
				stats_writer_.publish(st);

				if (fid == 0 || fid == 60 || (fid % 300) == 0)
				{
					uint64_t sum = 0;
					for (uint32_t sy = 0; sy < cfg_.eye_height; sy += 32)
					{
						const uint8_t * row = base + size_t(sy) * row_pitch;
						for (uint32_t sx = 0; sx < cfg_.eye_width * 2; sx += 32)
							sum += row[sx * 4] + row[sx * 4 + 1] + row[sx * 4 + 2];
					}
					drv_log("Present: sent fid=" + std::to_string(fid) + " okL=" + std::to_string(okL) +
					        " bytesL=" + std::to_string(wire_left_.size()) +
					        " okR=" + std::to_string(okR) + " bytesR=" + std::to_string(wire_right_.size()) +
					        " pixelSum=" + std::to_string(sum));
				}

				d3d_ctx_->Unmap(cur_staging, 0);
			}
		}
		if (km)
		{
			if (km_locked)
				km->ReleaseSync(0);
			km->Release();
		}
		shared_tex->Release();
	}

	void WaitForPresent() override
	{
		const auto frame_period = std::chrono::microseconds(static_cast<int64_t>(1'000'000.0 / cfg_.refresh_hz));
		next_vsync_ += frame_period;
		const auto now = std::chrono::steady_clock::now();
		if (next_vsync_ > now)
			std::this_thread::sleep_until(next_vsync_);
		else
			next_vsync_ = now;
		last_vsync_tp_ = std::chrono::steady_clock::now();
	}

	bool GetTimeSinceLastVsync(float * pfSecondsSinceLastVsync, uint64_t * pulFrameCounter) override
	{
		if (pfSecondsSinceLastVsync)
		{
			const auto now = std::chrono::steady_clock::now();
			*pfSecondsSinceLastVsync = (last_vsync_tp_.time_since_epoch().count() > 0)
			                                   ? static_cast<float>(std::chrono::duration<double>(now - last_vsync_tp_).count())
			                                   : 0.0f;
		}
		if (pulFrameCounter)
			*pulFrameCounter = frame_counter_;
		return true;
	}

private:
	wivrn_win::StreamerConfig cfg_;
	wivrn_win::NetTransport * net_ = nullptr;
	wivrn_win::VrcftOscBridge * vrcft_ = nullptr;
	vr::TrackedDeviceIndex_t object_id_ = vr::k_unTrackedDeviceIndexInvalid;
	vr::VRInputComponentHandle_t proximity_handle_ = vr::k_ulInvalidInputComponentHandle;

	ID3D11Device * d3d_device_ = nullptr;
	ID3D11DeviceContext * d3d_ctx_ = nullptr;
	ID3D11Texture2D * staging_tex_[2] = {nullptr, nullptr};
	int staging_idx_ = 0;
	uint32_t staging_w_ = 0;
	uint32_t staging_h_ = 0;
	DXGI_FORMAT staging_fmt_ = DXGI_FORMAT_UNKNOWN;

	std::unique_ptr<wivrn_win::PyroWaveHybridEncoder> enc_left_;
	std::unique_ptr<wivrn_win::PyroWaveHybridEncoder> enc_right_;
	std::vector<uint8_t> wire_left_;
	std::vector<uint8_t> wire_right_;
	std::vector<uint8_t> hdr_unpack_buf_;
	float last_pred_s_ = 0.0f;
	float last_congestion_scale_ = 1.0f;

	uint64_t frame_counter_ = 0;
	int present_err_logged_ = 0;
	std::chrono::steady_clock::time_point next_vsync_{};
	std::chrono::steady_clock::time_point last_vsync_tp_{};
	std::chrono::steady_clock::time_point last_settings_poll_{};
	std::chrono::steady_clock::time_point last_status_push_{};
	std::chrono::steady_clock::time_point last_present_tp_{};
	std::mutex submitted_pose_mtx_;
	wivrn_win::HeadsetPose submitted_pose_{};
	bool has_submitted_pose_ = false;
	float ema_fps_ = 0.0f;
	float ema_enc_ms_ = 0.0f;
	float ema_pres_ms_ = 0.0f;
	float last_total_mbps_ = 0.0f;
	float last_raw_mbps_ = 0.0f;
	float last_periph_mbps_ = 0.0f;
	float last_client_ipd_ = 0.0f;
	float last_fov_tangents_[2][4] = {};
	bool has_last_eye_local_ = false;
	wivrn_win::EyeLocalPose last_eye_local_[2]{};
	float last_hmd_bat_ = -1.0f;
	bool last_hmd_charging_ = false;
	bool last_wivrn_mode_ = false;
	uint16_t eff_fovea_size_ = 256;
	bool eff_rgb444_ = true;
	wivrn_win::LiveStatsWriter stats_writer_;
};

class PyroWaveControllerDriver final : public vr::ITrackedDeviceServerDriver
{
public:
	PyroWaveControllerDriver(int hand, uint64_t universe_id, wivrn_win::NetTransport * net) :
	        hand_(hand), universe_id_(universe_id), net_(net)
	{
	}

	vr::EVRInitError Activate(uint32_t unObjectId) override
	{
		object_id_ = unObjectId;
		auto props = vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id_);

		const bool is_left = (hand_ == 0);
		vr::VRProperties()->SetStringProperty(props, vr::Prop_ModelNumber_String, is_left ? "WiVRn Touch Left" : "WiVRn Touch Right");
		vr::VRProperties()->SetStringProperty(props, vr::Prop_ManufacturerName_String, "Oculus");
		vr::VRProperties()->SetStringProperty(props, vr::Prop_RenderModelName_String, is_left ? "oculus_quest2_controller_left" : "oculus_quest2_controller_right");
		vr::VRProperties()->SetStringProperty(props, vr::Prop_InputProfilePath_String, "{oculus}/input/touch_profile.json");
		vr::VRProperties()->SetStringProperty(props, vr::Prop_ControllerType_String, "oculus_touch");
		vr::VRProperties()->SetInt32Property(props, vr::Prop_ControllerRoleHint_Int32,
		                                     is_left ? vr::TrackedControllerRole_LeftHand : vr::TrackedControllerRole_RightHand);
		vr::VRProperties()->SetUint64Property(props, vr::Prop_CurrentUniverseId_Uint64, universe_id_);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_DeviceProvidesBatteryStatus_Bool, true);

		auto * di = vr::VRDriverInput();
		di->CreateScalarComponent(props, "/input/trigger/value", &h_trigger_val_, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
		di->CreateBooleanComponent(props, "/input/trigger/click", &h_trigger_click_);
		di->CreateBooleanComponent(props, "/input/trigger/touch", &h_trigger_touch_);
		di->CreateScalarComponent(props, "/input/grip/value", &h_grip_val_, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedOneSided);
		di->CreateBooleanComponent(props, "/input/grip/click", &h_grip_click_);
		di->CreateScalarComponent(props, "/input/joystick/x", &h_joy_x_, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
		di->CreateScalarComponent(props, "/input/joystick/y", &h_joy_y_, vr::VRScalarType_Absolute, vr::VRScalarUnits_NormalizedTwoSided);
		di->CreateBooleanComponent(props, "/input/joystick/click", &h_joy_click_);
		di->CreateBooleanComponent(props, "/input/joystick/touch", &h_joy_touch_);
		di->CreateBooleanComponent(props, is_left ? "/input/x/click" : "/input/a/click", &h_btn_a_);
		di->CreateBooleanComponent(props, is_left ? "/input/x/touch" : "/input/a/touch", &h_btn_a_touch_);
		di->CreateBooleanComponent(props, is_left ? "/input/y/click" : "/input/b/click", &h_btn_b_);
		di->CreateBooleanComponent(props, is_left ? "/input/y/touch" : "/input/b/touch", &h_btn_b_touch_);
		di->CreateBooleanComponent(props, "/input/thumbrest/touch", &h_thumbrest_touch_);
		di->CreateBooleanComponent(props, "/input/system/click", &h_btn_sys_);
		di->CreateHapticComponent(props, "/output/haptic", &h_haptic_);

		// 31-bone OpenVR hand skeleton for VRChat & Half-Life: Alyx finger curl gestures
		init_default_skeleton();
		di->CreateSkeletonComponent(
		        props,
		        is_left ? "/input/skeleton/left" : "/input/skeleton/right",
		        is_left ? "/skeleton/hand/left" : "/skeleton/hand/right",
		        "/pose/raw",
		        vr::VRSkeletalTracking_Estimated,
		        skel_bones_,
		        31,
		        &h_skeleton_);

		drv_log(std::string("Activate: Controller ") + (is_left ? "LEFT" : "RIGHT") + " activated (touch + skeleton + velocity)");
		return vr::VRInitError_None;
	}

	void Deactivate() override
	{
		object_id_ = vr::k_unTrackedDeviceIndexInvalid;
	}

	void EnterStandby() override {}
	void * GetComponent(const char *) override { return nullptr; }

	void DebugRequest(const char *, char * pchResponseBuffer, uint32_t unResponseBufferSize) override
	{
		if (unResponseBufferSize > 0)
			pchResponseBuffer[0] = '\0';
	}

	vr::DriverPose_t GetPose() override
	{
		vr::DriverPose_t pose{};
		const auto st = net_ ? net_->latest_controller(hand_) : wivrn_win::ControllerState{};
		pose.deviceIsConnected = st.connected;
		pose.poseIsValid = st.connected;
		pose.result = st.connected ? vr::TrackingResult_Running_OK : vr::TrackingResult_Uninitialized;
		pose.qWorldFromDriverRotation = {1.0, 0.0, 0.0, 0.0};
		pose.qDriverFromHeadRotation = {1.0, 0.0, 0.0, 0.0};
		pose.vecPosition[0] = st.grip_pos[0];
		pose.vecPosition[1] = st.grip_pos[1];
		pose.vecPosition[2] = st.grip_pos[2];
		pose.vecVelocity[0] = st.vel[0];
		pose.vecVelocity[1] = st.vel[1];
		pose.vecVelocity[2] = st.vel[2];
		pose.vecAngularVelocity[0] = st.ang_vel[0];
		pose.vecAngularVelocity[1] = st.ang_vel[1];
		pose.vecAngularVelocity[2] = st.ang_vel[2];
		double qw = st.grip_quat[0], qx = st.grip_quat[1], qy = st.grip_quat[2], qz = st.grip_quat[3];
		double qlen = std::sqrt(qw * qw + qx * qx + qy * qy + qz * qz);
		if (qlen > 1e-4)
		{
			qw /= qlen; qx /= qlen; qy /= qlen; qz /= qlen;
		}
		else
		{
			qw = 1.0; qx = qy = qz = 0.0;
		}
		pose.qRotation = {qw, qx, qy, qz};
		return pose;
	}

	void RunFrame()
	{
		if (object_id_ == vr::k_unTrackedDeviceIndexInvalid)
			return;
		const auto st = net_ ? net_->latest_controller(hand_) : wivrn_win::ControllerState{};
		vr::VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, GetPose(), sizeof(vr::DriverPose_t));
		if (!st.connected)
			return;

		auto * di = vr::VRDriverInput();
		di->UpdateScalarComponent(h_trigger_val_, st.trigger, 0.0);
		di->UpdateBooleanComponent(h_trigger_click_, st.trigger_click || st.trigger > 0.8f, 0.0);
		di->UpdateBooleanComponent(h_trigger_touch_, st.trigger_touch || st.trigger > 0.05f, 0.0);
		di->UpdateScalarComponent(h_grip_val_, st.squeeze, 0.0);
		di->UpdateBooleanComponent(h_grip_click_, st.squeeze_click || st.squeeze > 0.8f, 0.0);
		di->UpdateScalarComponent(h_joy_x_, st.thumbstick_x, 0.0);
		di->UpdateScalarComponent(h_joy_y_, st.thumbstick_y, 0.0);
		di->UpdateBooleanComponent(h_joy_click_, st.thumbstick_click, 0.0);
		di->UpdateBooleanComponent(h_joy_touch_, st.thumbstick_touch, 0.0);
		di->UpdateBooleanComponent(h_btn_a_, st.btn_a, 0.0);
		di->UpdateBooleanComponent(h_btn_a_touch_, st.btn_a_touch || st.btn_a, 0.0);
		di->UpdateBooleanComponent(h_btn_b_, st.btn_b, 0.0);
		di->UpdateBooleanComponent(h_btn_b_touch_, st.btn_b_touch || st.btn_b, 0.0);
		di->UpdateBooleanComponent(h_thumbrest_touch_, st.thumbrest_touch || st.thumbstick_touch || st.btn_a_touch || st.btn_b_touch, 0.0);
		di->UpdateBooleanComponent(h_btn_sys_, st.btn_system || st.btn_menu, 0.0);

		if (h_skeleton_ != vr::k_ulInvalidInputComponentHandle)
		{
			update_finger_curls(st);
			di->UpdateSkeletonComponent(h_skeleton_, vr::VRSkeletalMotionRange_WithController, skel_bones_, 31);
			di->UpdateSkeletonComponent(h_skeleton_, vr::VRSkeletalMotionRange_WithoutController, skel_bones_, 31);
		}

		// Auto-sync controller battery percentage & charging status
		if (net_)
		{
			const auto bat = net_->battery(hand_ == 0 ? 1 : 2);
			if (bat.valid && (std::abs(bat.charge - last_bat_) > 0.01f || bat.charging != last_charging_))
			{
				last_bat_ = bat.charge;
				last_charging_ = bat.charging;
				auto props = vr::VRProperties()->TrackedDeviceToPropertyContainer(object_id_);
				vr::VRProperties()->SetFloatProperty(props, vr::Prop_DeviceBatteryPercentage_Float, bat.charge);
				vr::VRProperties()->SetBoolProperty(props, vr::Prop_DeviceIsCharging_Bool, bat.charging);
			}
		}
	}

	vr::VRInputComponentHandle_t haptic_handle() const { return h_haptic_; }

private:
	void init_default_skeleton()
	{
		for (int i = 0; i < 31; ++i)
		{
			skel_bones_[i].position = {0.0f, 0.0f, 0.0f, 1.0f};
			skel_bones_[i].orientation = {1.0f, 0.0f, 0.0f, 0.0f};
		}
	}

	static vr::HmdQuaternionf_t curl_quat(float rad)
	{
		const float h = rad * 0.5f;
		return {std::cos(h), std::sin(h), 0.0f, 0.0f};
	}

	void update_finger_curls(const wivrn_win::ControllerState & st)
	{
		const float thumb_curl = (st.thumbrest_touch || st.thumbstick_touch || st.btn_a_touch || st.btn_b_touch) ? 0.65f : 0.05f;
		const float index_curl = std::clamp(st.trigger, st.trigger_touch ? 0.25f : 0.0f, 1.0f);
		const float grip_curl = std::clamp(st.squeeze, st.squeeze_touch ? 0.25f : 0.0f, 1.0f);

		// OpenVR 31-bone hand indices: Thumb(2-4), Index(6-9), Middle(11-14), Ring(16-19), Pinky(21-24)
		for (int b = 2; b <= 4; ++b) skel_bones_[b].orientation = curl_quat(thumb_curl * 0.7f);
		for (int b = 7; b <= 9; ++b) skel_bones_[b].orientation = curl_quat(index_curl * 1.15f);
		for (int b = 12; b <= 14; ++b) skel_bones_[b].orientation = curl_quat(grip_curl * 1.2f);
		for (int b = 17; b <= 19; ++b) skel_bones_[b].orientation = curl_quat(grip_curl * 1.2f);
		for (int b = 22; b <= 24; ++b) skel_bones_[b].orientation = curl_quat(grip_curl * 1.2f);
	}

	int hand_ = 0;
	uint64_t universe_id_ = 30;
	wivrn_win::NetTransport * net_ = nullptr;
	vr::TrackedDeviceIndex_t object_id_ = vr::k_unTrackedDeviceIndexInvalid;
	vr::VRInputComponentHandle_t h_trigger_val_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_trigger_click_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_trigger_touch_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_grip_val_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_grip_click_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_joy_x_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_joy_y_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_joy_click_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_joy_touch_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_btn_a_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_btn_a_touch_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_btn_b_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_btn_b_touch_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_thumbrest_touch_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_btn_sys_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_haptic_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRInputComponentHandle_t h_skeleton_ = vr::k_ulInvalidInputComponentHandle;
	vr::VRBoneTransform_t skel_bones_[31]{};
	float last_bat_ = -1.0f;
	bool last_charging_ = false;
};

class PyroWaveServerProvider final : public vr::IServerTrackedDeviceProvider
{
public:
	vr::EVRInitError Init(vr::IVRDriverContext * pDriverContext) override
	{
		VR_INIT_SERVER_DRIVER_CONTEXT(pDriverContext);
		cfg_ = load_steamvr_settings(wivrn_win::load_config_file(get_config_path()));
		net_ = std::make_unique<wivrn_win::NetTransport>();
		net_->set_stream_dims(cfg_.eye_width, cfg_.eye_height, cfg_.refresh_hz);
		net_->set_audio_enabled(cfg_.stream_audio);
		net_->set_mic_enabled(cfg_.stream_mic);
		net_->start(cfg_.port, cfg_.tcp_only);

		vrcft_ = std::make_unique<wivrn_win::VrcftOscBridge>();
		vrcft_->set_enabled(cfg_.vrcft_passthrough);
		vrcft_->start(9759, 8888);

		hmd_ = std::make_unique<PyroWaveHmdDriver>(cfg_, net_.get(), vrcft_.get());
		vr::VRServerDriverHost()->TrackedDeviceAdded(
		        "WIVRN_PYROWAVE_STEAMFRAME_0",
		        vr::TrackedDeviceClass_HMD,
		        hmd_.get());

		ctrl_left_ = std::make_unique<PyroWaveControllerDriver>(0, cfg_.universe_id, net_.get());
		vr::VRServerDriverHost()->TrackedDeviceAdded(
		        "WIVRN_PYROWAVE_CTRL_L",
		        vr::TrackedDeviceClass_Controller,
		        ctrl_left_.get());

		ctrl_right_ = std::make_unique<PyroWaveControllerDriver>(1, cfg_.universe_id, net_.get());
		vr::VRServerDriverHost()->TrackedDeviceAdded(
		        "WIVRN_PYROWAVE_CTRL_R",
		        vr::TrackedDeviceClass_Controller,
		        ctrl_right_.get());

		return vr::VRInitError_None;
	}

	void Cleanup() override
	{
		ctrl_right_.reset();
		ctrl_left_.reset();
		hmd_.reset();
		if (vrcft_)
		{
			vrcft_->stop();
			vrcft_.reset();
		}
		if (net_)
		{
			net_->stop();
			net_.reset();
		}
		VR_CLEANUP_SERVER_DRIVER_CONTEXT();
	}

	const char * const * GetInterfaceVersions() override { return vr::k_InterfaceVersions; }
	void RunFrame() override
	{
		if (hmd_)
			hmd_->RunFrame();
		if (ctrl_left_)
			ctrl_left_->RunFrame();
		if (ctrl_right_)
			ctrl_right_->RunFrame();

		// Forward OpenVR controller haptic vibration events to connected WiVRn headset
		vr::VREvent_t ev{};
		while (vr::VRServerDriverHost()->PollNextEvent(&ev, sizeof(ev)))
		{
			if (ev.eventType == vr::VREvent_Input_HapticVibration && net_ && (!hmd_ || hmd_->haptics_enabled()))
			{
				const auto & hv = ev.data.hapticVibration;
				const float amp = std::clamp(hv.fAmplitude * (hmd_ ? hmd_->haptic_strength() : 1.0f), 0.0f, 1.0f);
				if (ctrl_left_ && hv.componentHandle == ctrl_left_->haptic_handle())
					net_->send_haptic(0, hv.fDurationSeconds, hv.fFrequency, amp);
				else if (ctrl_right_ && hv.componentHandle == ctrl_right_->haptic_handle())
					net_->send_haptic(1, hv.fDurationSeconds, hv.fFrequency, amp);
			}
		}
	}
	bool ShouldBlockStandbyMode() override { return false; }
	void EnterStandby() override {}
	void LeaveStandby() override {}

private:
	wivrn_win::StreamerConfig cfg_;
	std::unique_ptr<wivrn_win::NetTransport> net_;
	std::unique_ptr<wivrn_win::VrcftOscBridge> vrcft_;
	std::unique_ptr<PyroWaveHmdDriver> hmd_;
	std::unique_ptr<PyroWaveControllerDriver> ctrl_left_;
	std::unique_ptr<PyroWaveControllerDriver> ctrl_right_;
};

/// Auto-launch SteamVR Watchdog: while SteamVR is closed, advertises `_wivrn._tcp.local.`
/// and listens on port 9757; the instant a headset connects, wakes SteamVR automatically.
class PyroWaveWatchdogProvider final : public vr::IVRWatchdogProvider
{
public:
	vr::EVRInitError Init(vr::IVRDriverContext * pDriverContext) override
	{
		VR_INIT_WATCHDOG_DRIVER_CONTEXT(pDriverContext);
		WSADATA wsa{};
		WSAStartup(MAKEWORD(2, 2), &wsa);
		cfg_ = wivrn_win::load_config_file(get_config_path());
		running_ = true;
		mdns_.start(cfg_.port, wivrn_win::WiVRnProtocolSession::protocol_version());
		thread_ = std::thread(&PyroWaveWatchdogProvider::watch_loop, this);
		return vr::VRInitError_None;
	}

	void Cleanup() override
	{
		running_ = false;
		mdns_.stop();
		if (listen_sock_ != INVALID_SOCKET)
		{
			closesocket(listen_sock_);
			listen_sock_ = INVALID_SOCKET;
		}
		if (thread_.joinable())
			thread_.join();
		WSACleanup();
		VR_CLEANUP_WATCHDOG_DRIVER_CONTEXT();
	}

private:
	void watch_loop()
	{
		SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (ls == INVALID_SOCKET)
			return;
		int yes = 1;
		setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = INADDR_ANY;
		addr.sin_port = htons(cfg_.port);
		if (bind(ls, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == SOCKET_ERROR ||
		    listen(ls, 1) == SOCKET_ERROR)
		{
			closesocket(ls);
			return;
		}
		listen_sock_ = ls;

		while (running_)
		{
			fd_set rfds;
			FD_ZERO(&rfds);
			FD_SET(ls, &rfds);
			timeval tv{0, 250000};
			int r = select(0, &rfds, nullptr, nullptr, &tv);
			if (r > 0 && FD_ISSET(ls, &rfds))
			{
				SOCKET cs = accept(ls, nullptr, nullptr);
				if (cs != INVALID_SOCKET)
					closesocket(cs);
				// Release port 9757 immediately so SteamVR's vrserver can bind it
				closesocket(ls);
				listen_sock_ = INVALID_SOCKET;
				mdns_.stop();
				drv_log("Watchdog: headset connection detected -> waking SteamVR!");
				vr::VRWatchdogHost()->WatchdogWakeUp(vr::TrackedDeviceClass_HMD);
				return;
			}
		}
	}

	wivrn_win::StreamerConfig cfg_;
	wivrn_win::MdnsAdvertiser mdns_;
	std::atomic<bool> running_{false};
	SOCKET listen_sock_ = INVALID_SOCKET;
	std::thread thread_;
};

PyroWaveServerProvider g_provider;
PyroWaveWatchdogProvider g_watchdog;

} // namespace

extern "C" __declspec(dllexport) void * HmdDriverFactory(const char * pInterfaceName, int * pReturnCode)
{
	if (std::strcmp(vr::IServerTrackedDeviceProvider_Version, pInterfaceName) == 0)
		return &g_provider;
	if (std::strcmp(vr::IVRWatchdogProvider_Version, pInterfaceName) == 0)
		return &g_watchdog;
	if (pReturnCode)
		*pReturnCode = vr::VRInitError_Init_InterfaceNotFound;
	return nullptr;
}
