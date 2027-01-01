/*
 * Native Windows SteamVR Driver — WiVRn PyroWave VR + Lossless RAW Fovea Streamer
 * Hooks into SteamVR via IVRVirtualDisplay (D3D11 shared texture), encodes both eyes
 * with PyroWave Vulkan compute shaders + 384x384 RAW NV12 fovea patch, and streams
 * over WinSock2 UDP/TCP to the Steam Frame WiVRn client.
 */

#include "config.h"
#include "net_transport.h"
#include "pyrowave_hybrid_encoder.h"

#include <openvr_driver.h>

#include <d3d11_1.h>
#include <dxgi.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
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

class PyroWaveHmdDriver final : public vr::ITrackedDeviceServerDriver,
                                public vr::IVRDisplayComponent,
                                public vr::IVRVirtualDisplay
{
public:
	PyroWaveHmdDriver(wivrn_win::StreamerConfig cfg, wivrn_win::NetTransport * net) :
	        cfg_(cfg), net_(net)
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
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserIpdMeters_Float, 0.063f);
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_UserHeadToEyeDepthMeters_Float, 0.015f);
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_DisplayFrequency_Float, cfg_.refresh_hz);
		vr::VRProperties()->SetFloatProperty(props, vr::Prop_SecondsFromVsyncToPhotons_Float, 0.011f);
		vr::VRProperties()->SetUint64Property(props, vr::Prop_CurrentUniverseId_Uint64, 30);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_IsOnDesktop_Bool, false);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_DisplayDebugMode_Bool, false);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_ContainsProximitySensor_Bool, true);
		vr::VRProperties()->SetBoolProperty(props, vr::Prop_HasDisplayComponent_Bool, true);
		vr::VRDriverInput()->CreateBooleanComponent(props, "/proximity", &proximity_handle_);
		vr::VRDriverInput()->UpdateBooleanComponent(proximity_handle_, true, 0.0);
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

			enc_left_ = std::make_unique<wivrn_win::PyroWaveHybridEncoder>(ep);
			enc_right_ = std::make_unique<wivrn_win::PyroWaveHybridEncoder>(ep);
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
		if (staging_tex_)
		{
			staging_tex_->Release();
			staging_tex_ = nullptr;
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

		const auto hp = net_ ? net_->latest_pose() : wivrn_win::HeadsetPose{};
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
		return pose;
	}

	void RunFrame()
	{
		if (object_id_ != vr::k_unTrackedDeviceIndexInvalid)
		{
			vr::VRServerDriverHost()->TrackedDevicePoseUpdated(object_id_, GetPose(), sizeof(vr::DriverPose_t));
			if (proximity_handle_ != vr::k_ulInvalidInputComponentHandle)
				vr::VRDriverInput()->UpdateBooleanComponent(proximity_handle_, true, 0.0);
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

	void GetProjectionRaw(vr::EVREye, float * pfLeft, float * pfRight, float * pfTop, float * pfBottom) override
	{
		// Symmetric 110 deg FOV matching Steam Frame optics
		constexpr float tan_half = 1.428148f; // tan(55 deg)
		*pfLeft = -tan_half;
		*pfRight = tan_half;
		*pfTop = -tan_half;
		*pfBottom = tan_half;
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

		if (!staging_tex_ || staging_w_ != desc.Width || staging_h_ != desc.Height || staging_fmt_ != desc.Format)
		{
			if (staging_tex_)
				staging_tex_->Release();
			D3D11_TEXTURE2D_DESC sdesc = desc;
			sdesc.Usage = D3D11_USAGE_STAGING;
			sdesc.BindFlags = 0;
			sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			sdesc.MiscFlags = 0;
			if (SUCCEEDED(d3d_device_->CreateTexture2D(&sdesc, nullptr, &staging_tex_)))
			{
				staging_w_ = desc.Width;
				staging_h_ = desc.Height;
				staging_fmt_ = desc.Format;
				drv_log("Present: staging created " + std::to_string(desc.Width) + "x" + std::to_string(desc.Height) +
				        " fmt=" + std::to_string(static_cast<int>(desc.Format)));
			}
		}

		if (staging_tex_ && desc.Width >= cfg_.eye_width * 2 && desc.Height >= cfg_.eye_height)
		{
			d3d_ctx_->CopyResource(staging_tex_, shared_tex);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(d3d_ctx_->Map(staging_tex_, 0, D3D11_MAP_READ, 0, &mapped)))
			{
				const bool is_bgra = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
				                      desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
				const auto hp = net_->latest_pose();
				const uint64_t fid = frame_counter_++;
				const auto * base = static_cast<const uint8_t *>(mapped.pData);

				bool okL = enc_left_->encode_rgba(base, mapped.RowPitch, is_bgra, hp.gaze_left[0], hp.gaze_left[1], wire_left_);
				if (okL)
					net_->send_frame(0, fid, wire_left_);
				bool okR = enc_right_->encode_rgba(
				        base + size_t(cfg_.eye_width) * 4,
				        mapped.RowPitch,
				        is_bgra,
				        hp.gaze_right[0],
				        hp.gaze_right[1],
				        wire_right_);
				if (okR)
					net_->send_frame(1, fid, wire_right_);

				if (fid == 0 || fid == 60 || (fid % 300) == 0)
				{
					uint64_t sum = 0;
					for (uint32_t sy = 0; sy < cfg_.eye_height; sy += 32)
					{
						const uint8_t * row = base + size_t(sy) * mapped.RowPitch;
						for (uint32_t sx = 0; sx < cfg_.eye_width * 2; sx += 32)
							sum += row[sx * 4] + row[sx * 4 + 1] + row[sx * 4 + 2];
					}
					drv_log("Present: sent fid=" + std::to_string(fid) + " okL=" + std::to_string(okL) +
					        " bytesL=" + std::to_string(wire_left_.size()) +
					        " okR=" + std::to_string(okR) + " bytesR=" + std::to_string(wire_right_.size()) +
					        " pixelSum=" + std::to_string(sum));
				}

				d3d_ctx_->Unmap(staging_tex_, 0);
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
	}

	bool GetTimeSinceLastVsync(float * pfSecondsSinceLastVsync, uint64_t * pulFrameCounter) override
	{
		if (pfSecondsSinceLastVsync)
			*pfSecondsSinceLastVsync = 0.0f;
		if (pulFrameCounter)
			*pulFrameCounter = frame_counter_;
		return true;
	}

private:
	wivrn_win::StreamerConfig cfg_;
	wivrn_win::NetTransport * net_ = nullptr;
	vr::TrackedDeviceIndex_t object_id_ = vr::k_unTrackedDeviceIndexInvalid;
	vr::VRInputComponentHandle_t proximity_handle_ = vr::k_ulInvalidInputComponentHandle;

	ID3D11Device * d3d_device_ = nullptr;
	ID3D11DeviceContext * d3d_ctx_ = nullptr;
	ID3D11Texture2D * staging_tex_ = nullptr;
	uint32_t staging_w_ = 0;
	uint32_t staging_h_ = 0;
	DXGI_FORMAT staging_fmt_ = DXGI_FORMAT_UNKNOWN;

	std::unique_ptr<wivrn_win::PyroWaveHybridEncoder> enc_left_;
	std::unique_ptr<wivrn_win::PyroWaveHybridEncoder> enc_right_;
	std::vector<uint8_t> wire_left_;
	std::vector<uint8_t> wire_right_;

	uint64_t frame_counter_ = 0;
	int present_err_logged_ = 0;
	std::chrono::steady_clock::time_point next_vsync_{};
};

class PyroWaveServerProvider final : public vr::IServerTrackedDeviceProvider
{
public:
	vr::EVRInitError Init(vr::IVRDriverContext * pDriverContext) override
	{
		VR_INIT_SERVER_DRIVER_CONTEXT(pDriverContext);
		cfg_ = wivrn_win::load_config_file(get_config_path());
		net_ = std::make_unique<wivrn_win::NetTransport>();
		net_->start(cfg_.port, cfg_.tcp_only);

		hmd_ = std::make_unique<PyroWaveHmdDriver>(cfg_, net_.get());
		vr::VRServerDriverHost()->TrackedDeviceAdded(
		        "WIVRN_PYROWAVE_STEAMFRAME_0",
		        vr::TrackedDeviceClass_HMD,
		        hmd_.get());
		return vr::VRInitError_None;
	}

	void Cleanup() override
	{
		hmd_.reset();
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
	}
	bool ShouldBlockStandbyMode() override { return false; }
	void EnterStandby() override {}
	void LeaveStandby() override {}

private:
	wivrn_win::StreamerConfig cfg_;
	std::unique_ptr<wivrn_win::NetTransport> net_;
	std::unique_ptr<PyroWaveHmdDriver> hmd_;
};

PyroWaveServerProvider g_provider;

} // namespace

extern "C" __declspec(dllexport) void * HmdDriverFactory(const char * pInterfaceName, int * pReturnCode)
{
	if (std::strcmp(vr::IServerTrackedDeviceProvider_Version, pInterfaceName) == 0)
		return &g_provider;
	if (pReturnCode)
		*pReturnCode = vr::VRInitError_Init_InterfaceNotFound;
	return nullptr;
}
