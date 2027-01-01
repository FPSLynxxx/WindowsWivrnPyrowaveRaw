/*
 * Native SteamVR Dashboard Overlay — PyroWave VR Settings Menu
 * Renders directly into the SteamVR Dashboard (laser pointer / mouse interactive)
 * with zero external UI dependencies (Win32 GDI -> D3D11 -> IVROverlay).
 * Live-updates `vr::VRSettings()` ("driver_wivrn_pyrowave") and %APPDATA%\WiVRnPyroWave\config.json.
 */

#include "config.h"
#include "live_stats.h"

#include <openvr.h>

#include <d3d11.h>
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace
{

constexpr int kCanvasW = 1024;
constexpr int kCanvasH = 986;
constexpr int kPerfW = 512;
constexpr int kPerfH = 236;
constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT kTrayId = 1001;
constexpr UINT kCmdShow = 2001;
constexpr UINT kCmdExit = 2002;

std::string get_config_path()
{
	char appdata[MAX_PATH]{};
	if (GetEnvironmentVariableA("APPDATA", appdata, MAX_PATH) > 0)
	{
		std::string dir = std::string(appdata) + "\\WiVRnPyroWave";
		CreateDirectoryA(dir.c_str(), nullptr);
		return dir + "\\config.json";
	}
	return "wivrn_pyrowave_windows.json";
}

void write_vr_settings(const wivrn_win::StreamerConfig & c)
{
	if (auto * s = vr::VRSettings())
	{
		const char * sec = wivrn_win::kVrSettingsSection;
		s->SetInt32(sec, "port", c.port);
		s->SetInt32(sec, "eye_width", static_cast<int32_t>(c.eye_width));
		s->SetInt32(sec, "eye_height", static_cast<int32_t>(c.eye_height));
		s->SetFloat(sec, "refresh_hz", c.refresh_hz);
		s->SetInt32(sec, "bitrate_mbps", static_cast<int32_t>(c.bitrate_mbps));
		s->SetInt32(sec, "fovea_raw_size", c.fovea_raw_size);
		s->SetInt32(sec, "fovea_feather", c.fovea_feather);
		s->SetFloat(sec, "cpd_nyquist", c.cpd_nyquist);
		s->SetFloat(sec, "chroma_cpd_scale", c.chroma_cpd_scale);
		s->SetFloat(sec, "ipd_mm", c.ipd_mm);
		s->SetFloat(sec, "fov_deg", c.fov_deg);
		s->SetInt32(sec, "universe_id", static_cast<int32_t>(c.universe_id));
		s->SetBool(sec, "tcp_only", c.tcp_only);
		s->SetBool(sec, "perf_overlay", c.perf_overlay);
		s->SetBool(sec, "fovea_rgb444", c.fovea_rgb444);
		s->SetBool(sec, "fovea_debug_box", c.fovea_debug_box);
		s->SetBool(sec, "fovea_warp", c.fovea_warp);
	}
	wivrn_win::save_config_file(get_config_path(), c);
}

wivrn_win::StreamerConfig read_vr_settings()
{
	auto c = wivrn_win::load_config_file(get_config_path());
	if (auto * s = vr::VRSettings())
	{
		const char * sec = wivrn_win::kVrSettingsSection;
		vr::EVRSettingsError err = vr::VRSettingsError_None;
		auto ri = [&](const char * k, int32_t d) {
			err = vr::VRSettingsError_None;
			int32_t v = s->GetInt32(sec, k, &err);
			return err == vr::VRSettingsError_None ? v : d;
		};
		auto rf = [&](const char * k, float d) {
			err = vr::VRSettingsError_None;
			float v = s->GetFloat(sec, k, &err);
			return err == vr::VRSettingsError_None ? v : d;
		};
		auto rb = [&](const char * k, bool d) {
			err = vr::VRSettingsError_None;
			bool v = s->GetBool(sec, k, &err);
			return err == vr::VRSettingsError_None ? v : d;
		};
		c.port = static_cast<uint16_t>(std::clamp<int32_t>(ri("port", c.port), 1024, 65535));
		c.eye_width = static_cast<uint32_t>(std::clamp<int32_t>(ri("eye_width", c.eye_width), 256, 5120)) & ~1u;
		c.eye_height = static_cast<uint32_t>(std::clamp<int32_t>(ri("eye_height", c.eye_height), 256, 5120)) & ~1u;
		c.refresh_hz = std::clamp(rf("refresh_hz", c.refresh_hz), 60.0f, 144.0f);
		c.bitrate_mbps = static_cast<uint32_t>(std::clamp<int32_t>(ri("bitrate_mbps", c.bitrate_mbps), 20, 1000));
		c.fovea_raw_size = static_cast<uint16_t>(std::clamp<int32_t>(ri("fovea_raw_size", c.fovea_raw_size), 0, 1024) & ~1);
		c.fovea_feather = static_cast<uint16_t>(std::clamp<int32_t>(ri("fovea_feather", c.fovea_feather), 0, 64));
		c.cpd_nyquist = std::clamp(rf("cpd_nyquist", c.cpd_nyquist), 4.0f, 64.0f);
		c.chroma_cpd_scale = std::clamp(rf("chroma_cpd_scale", c.chroma_cpd_scale), 0.5f, 4.0f);
		c.ipd_mm = std::clamp(rf("ipd_mm", c.ipd_mm), 50.0f, 80.0f);
		c.fov_deg = std::clamp(rf("fov_deg", c.fov_deg), 70.0f, 130.0f);
		c.universe_id = static_cast<uint64_t>(std::max<int32_t>(1, ri("universe_id", static_cast<int32_t>(c.universe_id))));
		c.tcp_only = rb("tcp_only", c.tcp_only);
		c.perf_overlay = rb("perf_overlay", c.perf_overlay);
		c.fovea_rgb444 = rb("fovea_rgb444", c.fovea_rgb444);
		c.fovea_debug_box = rb("fovea_debug_box", c.fovea_debug_box);
		c.fovea_warp = rb("fovea_warp", c.fovea_warp);
	}
	return c;
}

struct HitButton
{
	RECT rect;
	int id;
};

struct OverlayApp
{
	ID3D11Device * d3d_dev = nullptr;
	ID3D11DeviceContext * d3d_ctx = nullptr;
	ID3D11Texture2D * tex = nullptr;
	ID3D11Texture2D * perf_tex = nullptr;
	vr::VROverlayHandle_t overlay = vr::k_ulOverlayHandleInvalid;
	vr::VROverlayHandle_t thumb = vr::k_ulOverlayHandleInvalid;
	vr::VROverlayHandle_t perf_overlay = vr::k_ulOverlayHandleInvalid;

	HDC mem_dc = nullptr;
	HBITMAP dib = nullptr;
	uint8_t * dib_bits = nullptr;
	HDC perf_dc = nullptr;
	HBITMAP perf_dib = nullptr;
	uint8_t * perf_bits = nullptr;
	HFONT font_title = nullptr;
	HFONT font_label = nullptr;
	HFONT font_small = nullptr;
	HFONT font_hud_big = nullptr;

	HWND hwnd = nullptr;
	NOTIFYICONDATAA nid{};
	bool tray_added = false;
	bool vr_ready = false;
	bool running = true;

	wivrn_win::StreamerConfig cfg{};
	wivrn_win::LiveStatsReader stats_reader;
	std::vector<float> enc_history = std::vector<float>(60, 0.0f);
	size_t enc_hist_idx = 0;
	std::vector<HitButton> buttons;
	int hover_id = -1;
	bool dirty = true;

	static LRESULT CALLBACK wnd_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
	{
		auto * self = reinterpret_cast<OverlayApp *>(GetWindowLongPtrA(wnd, GWLP_USERDATA));
		if (msg == WM_NCCREATE)
		{
			auto * cs = reinterpret_cast<CREATESTRUCTA *>(lp);
			SetWindowLongPtrA(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
			return DefWindowProcA(wnd, msg, wp, lp);
		}
		if (!self)
			return DefWindowProcA(wnd, msg, wp, lp);

		switch (msg)
		{
			case WM_PAINT: {
				PAINTSTRUCT ps{};
				HDC dc = BeginPaint(wnd, &ps);
				RECT rc{};
				GetClientRect(wnd, &rc);
				if (self->mem_dc && rc.right > 0 && rc.bottom > 0)
				{
					SetStretchBltMode(dc, HALFTONE);
					SetBrushOrgEx(dc, 0, 0, nullptr);
					StretchBlt(dc, 0, 0, rc.right, rc.bottom, self->mem_dc, 0, 0, kCanvasW, kCanvasH, SRCCOPY);
				}
				EndPaint(wnd, &ps);
				return 0;
			}
			case WM_MOUSEMOVE: {
				RECT rc{};
				GetClientRect(wnd, &rc);
				if (rc.right > 0 && rc.bottom > 0)
				{
					float cx = float(GET_X_LPARAM(lp)) * float(kCanvasW) / float(rc.right);
					float cy = float(GET_Y_LPARAM(lp)) * float(kCanvasH) / float(rc.bottom);
					int h = self->hit_test_topdown(cx, cy);
					if (h != self->hover_id)
					{
						self->hover_id = h;
						self->dirty = true;
					}
				}
				return 0;
			}
			case WM_LBUTTONUP: {
				RECT rc{};
				GetClientRect(wnd, &rc);
				if (rc.right > 0 && rc.bottom > 0)
				{
					float cx = float(GET_X_LPARAM(lp)) * float(kCanvasW) / float(rc.right);
					float cy = float(GET_Y_LPARAM(lp)) * float(kCanvasH) / float(rc.bottom);
					int h = self->hit_test_topdown(cx, cy);
					if (h >= 0)
						self->handle_click(h);
				}
				return 0;
			}
			case WM_CLOSE:
				// Hide to system tray instead of killing the in-VR Dashboard + Perf HUD
				if (self->vr_ready)
				{
					ShowWindow(wnd, SW_HIDE);
					return 0;
				}
				self->running = false;
				DestroyWindow(wnd);
				return 0;
			case kTrayMsg:
				if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK)
				{
					self->cfg = read_vr_settings();
					self->dirty = true;
					ShowWindow(wnd, SW_SHOWNORMAL);
					SetForegroundWindow(wnd);
				}
				else if (lp == WM_RBUTTONUP)
				{
					POINT pt{};
					GetCursorPos(&pt);
					HMENU menu = CreatePopupMenu();
					AppendMenuA(menu, MF_STRING, kCmdShow, "Open PyroWave VR Settings");
					AppendMenuA(menu, MF_SEPARATOR, 0, nullptr);
					AppendMenuA(menu, MF_STRING, kCmdExit, "Exit");
					SetForegroundWindow(wnd);
					UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, wnd, nullptr);
					DestroyMenu(menu);
					if (cmd == kCmdShow)
					{
						self->cfg = read_vr_settings();
						self->dirty = true;
						ShowWindow(wnd, SW_SHOWNORMAL);
						SetForegroundWindow(wnd);
					}
					else if (cmd == kCmdExit)
					{
						self->running = false;
					}
				}
				return 0;
			case WM_DESTROY:
				self->running = false;
				return 0;
		}
		return DefWindowProcA(wnd, msg, wp, lp);
	}

	bool init(HINSTANCE hinst)
	{
		// Create top-down 32-bit BGRA DIB for both Desktop Window and VR Dashboard Overlay
		BITMAPINFO bmi{};
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = kCanvasW;
		bmi.bmiHeader.biHeight = -kCanvasH; // top-down
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;
		mem_dc = CreateCompatibleDC(nullptr);
		dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void **>(&dib_bits), nullptr, 0);
		SelectObject(mem_dc, dib);

		BITMAPINFO pbmi = bmi;
		pbmi.bmiHeader.biWidth = kPerfW;
		pbmi.bmiHeader.biHeight = -kPerfH;
		perf_dc = CreateCompatibleDC(nullptr);
		perf_dib = CreateDIBSection(perf_dc, &pbmi, DIB_RGB_COLORS, reinterpret_cast<void **>(&perf_bits), nullptr, 0);
		SelectObject(perf_dc, perf_dib);

		font_title = CreateFontA(30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
		font_label = CreateFontA(22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
		font_small = CreateFontA(17, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
		font_hud_big = CreateFontA(26, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Consolas");

		// Native Windows Desktop Settings Window (works alongside or without SteamVR)
		WNDCLASSA wc{};
		wc.lpfnWndProc = wnd_proc;
		wc.hInstance = hinst;
		wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
		wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
		wc.lpszClassName = "PyroWaveVRDesktopSettingsWnd";
		RegisterClassA(&wc);

		RECT wr{0, 0, 920, 790};
		AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
		hwnd = CreateWindowExA(
		        0, wc.lpszClassName, "PyroWave VR - SteamVR Settings",
		        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
		        wr.right - wr.left, wr.bottom - wr.top,
		        nullptr, nullptr, hinst, this);
		if (hwnd)
		{
			ShowWindow(hwnd, SW_SHOWNORMAL);
			UpdateWindow(hwnd);
			nid.cbSize = sizeof(nid);
			nid.hWnd = hwnd;
			nid.uID = kTrayId;
			nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
			nid.uCallbackMessage = kTrayMsg;
			nid.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
			std::snprintf(nid.szTip, sizeof(nid.szTip), "PyroWave VR - SteamVR Settings");
			tray_added = Shell_NotifyIconA(NIM_ADD, &nid) != FALSE;
		}

		// Connect to SteamVR if running (provides in-VR Dashboard tab + floating Perf HUD)
		vr::EVRInitError vr_err = vr::VRInitError_None;
		vr::VR_Init(&vr_err, vr::VRApplication_Overlay);
		if (vr_err == vr::VRInitError_None)
		{
			D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
			if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &d3d_dev, nullptr, &d3d_ctx)))
			{
				D3D11_TEXTURE2D_DESC td{};
				td.Width = kCanvasW;
				td.Height = kCanvasH;
				td.MipLevels = 1;
				td.ArraySize = 1;
				td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
				td.SampleDesc.Count = 1;
				td.Usage = D3D11_USAGE_DEFAULT;
				td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				d3d_dev->CreateTexture2D(&td, nullptr, &tex);

				D3D11_TEXTURE2D_DESC ptd = td;
				ptd.Width = kPerfW;
				ptd.Height = kPerfH;
				d3d_dev->CreateTexture2D(&ptd, nullptr, &perf_tex);
			}

			auto * ov = vr::VROverlay();
			if (ov && tex && ov->CreateDashboardOverlay("wivrn.pyrowave.settings", "PyroWave VR", &overlay, &thumb) == vr::VROverlayError_None)
			{
				vr_ready = true;
				ov->SetOverlayWidthInMeters(overlay, 2.4f);
				ov->SetOverlayInputMethod(overlay, vr::VROverlayInputMethod_Mouse);
				vr::HmdVector2_t scale{float(kCanvasW), float(kCanvasH)};
				ov->SetOverlayMouseScale(overlay, &scale);

				char exe_path[MAX_PATH]{};
				if (GetModuleFileNameA(nullptr, exe_path, MAX_PATH) > 0)
				{
					std::string dir(exe_path);
					auto slash = dir.find_last_of("\\/");
					if (slash != std::string::npos)
					{
						std::string icon = dir.substr(0, slash + 1) + "pyrowave_icon.png";
						if (GetFileAttributesA(icon.c_str()) != INVALID_FILE_ATTRIBUTES)
							ov->SetOverlayFromFile(thumb, icon.c_str());
					}
				}
			}

			if (ov && perf_tex && ov->CreateOverlay("wivrn.pyrowave.perf", "PyroWave Perf HUD", &perf_overlay) == vr::VROverlayError_None)
			{
				// Parked directly below the 384x384 center fovea (~-8.2 deg top edge)
				ov->SetOverlayWidthInMeters(perf_overlay, 0.36f);
				ov->SetOverlayAlpha(perf_overlay, 0.92f);
				ov->SetOverlaySortOrder(perf_overlay, 100);
				vr::HmdMatrix34_t hud_xform{};
				hud_xform.m[0][0] = 1.0f;
				hud_xform.m[1][1] = 0.9848f; // ~10 deg upward tilt toward eyes
				hud_xform.m[1][2] = 0.1736f;
				hud_xform.m[2][1] = -0.1736f;
				hud_xform.m[2][2] = 0.9848f;
				hud_xform.m[0][3] = 0.0f;
				hud_xform.m[1][3] = -0.22f;  // just below the center fovea
				hud_xform.m[2][3] = -1.05f;  // 1.05 m in front
				ov->SetOverlayTransformTrackedDeviceRelative(perf_overlay, vr::k_unTrackedDeviceIndex_Hmd, &hud_xform);
			}
		}

		cfg = read_vr_settings();
		if (vr_ready && perf_overlay != vr::k_ulOverlayHandleInvalid && vr::VROverlay())
		{
			if (cfg.perf_overlay)
				vr::VROverlay()->ShowOverlay(perf_overlay);
			else
				vr::VROverlay()->HideOverlay(perf_overlay);
		}
		return (hwnd != nullptr || vr_ready);
	}

	void shutdown()
	{
		if (tray_added)
		{
			Shell_NotifyIconA(NIM_DELETE, &nid);
			tray_added = false;
		}
		if (hwnd && IsWindow(hwnd))
			DestroyWindow(hwnd);
		if (font_title) DeleteObject(font_title);
		if (font_label) DeleteObject(font_label);
		if (font_small) DeleteObject(font_small);
		if (font_hud_big) DeleteObject(font_hud_big);
		if (dib) DeleteObject(dib);
		if (mem_dc) DeleteDC(mem_dc);
		if (perf_dib) DeleteObject(perf_dib);
		if (perf_dc) DeleteDC(perf_dc);
		if (tex) tex->Release();
		if (perf_tex) perf_tex->Release();
		if (d3d_ctx) d3d_ctx->Release();
		if (d3d_dev) d3d_dev->Release();
		if (vr_ready)
			vr::VR_Shutdown();
	}

	void fill_round_rect(RECT r, int radius, COLORREF fill, COLORREF border)
	{
		HBRUSH br = CreateSolidBrush(fill);
		HPEN pen = CreatePen(PS_SOLID, 1, border);
		HGDIOBJ oldB = SelectObject(mem_dc, br);
		HGDIOBJ oldP = SelectObject(mem_dc, pen);
		RoundRect(mem_dc, r.left, r.top, r.right, r.bottom, radius, radius);
		SelectObject(mem_dc, oldB);
		SelectObject(mem_dc, oldP);
		DeleteObject(br);
		DeleteObject(pen);
	}

	void draw_text(const char * txt, RECT r, HFONT font, COLORREF col, UINT fmt = DT_LEFT | DT_VCENTER | DT_SINGLELINE)
	{
		SelectObject(mem_dc, font);
		SetTextColor(mem_dc, col);
		SetBkMode(mem_dc, TRANSPARENT);
		DrawTextA(mem_dc, txt, -1, &r, fmt);
	}

	void render()
	{
		buttons.clear();

		// Dark slate background
		RECT bg{0, 0, kCanvasW, kCanvasH};
		HBRUSH bgBr = CreateSolidBrush(RGB(14, 18, 28));
		FillRect(mem_dc, &bg, bgBr);
		DeleteObject(bgBr);

		// Header card
		fill_round_rect({24, 18, kCanvasW - 24, 96}, 16, RGB(22, 30, 46), RGB(52, 84, 128));
		draw_text("PyroWave VR  -  SteamVR Settings", {44, 24, 620, 62}, font_title, RGB(235, 245, 255));

		const double bpp = cfg.fovea_rgb444 ? 3.0 : 1.5;
		const double raw_mbps = (cfg.fovea_raw_size > 0)
		                                ? (double(cfg.fovea_raw_size) * cfg.fovea_raw_size * bpp * 8.0 * 2.0 * cfg.refresh_hz) / 1e6
		                                : 0.0;
		char sub[192];
		std::snprintf(sub, sizeof(sub), "Peripheral: %u Mbps  |  RAW Fovea: ~%.0f Mbps  |  Total Est: ~%.0f Mbps  |  Port %u",
		              cfg.bitrate_mbps, raw_mbps, double(cfg.bitrate_mbps) + raw_mbps, cfg.port);
		draw_text(sub, {44, 60, kCanvasW - 44, 88}, font_small, RGB(130, 210, 255));

		struct RowSpec
		{
			const char * name;
			std::string val;
			float frac;
			int dec_id;
			int inc_id;
			bool live;
		};

		char b_bit[32], b_fov_sz[32], b_fth[32], b_cpd[32], b_chr[32], b_ipd[32], b_fov[32], b_res[32], b_hz[32];
		std::snprintf(b_bit, sizeof(b_bit), "%u Mbps", cfg.bitrate_mbps);
		if (cfg.fovea_raw_size == 0)
			std::snprintf(b_fov_sz, sizeof(b_fov_sz), "Off (Pure Wavelet)");
		else
			std::snprintf(b_fov_sz, sizeof(b_fov_sz), "%u x %u px", cfg.fovea_raw_size, cfg.fovea_raw_size);
		std::snprintf(b_fth, sizeof(b_fth), "%u px", cfg.fovea_feather);
		std::snprintf(b_cpd, sizeof(b_cpd), "%.1f cpd", cfg.cpd_nyquist);
		std::snprintf(b_chr, sizeof(b_chr), "%.2f x", cfg.chroma_cpd_scale);
		std::snprintf(b_ipd, sizeof(b_ipd), "%.1f mm", cfg.ipd_mm);
		std::snprintf(b_fov, sizeof(b_fov), "%.0f deg", cfg.fov_deg);
		std::snprintf(b_res, sizeof(b_res), "%u x %u", cfg.eye_width, cfg.eye_height);
		std::snprintf(b_hz, sizeof(b_hz), "%.0f Hz", cfg.refresh_hz);

		std::vector<RowSpec> rows = {
		        {"Peripheral Bitrate", b_bit, (cfg.bitrate_mbps - 20.0f) / 580.0f, 10, 11, true},
		        {"RAW Fovea Size", b_fov_sz, cfg.fovea_raw_size / 768.0f, 12, 13, true},
		        {"RAW Fovea Format", cfg.fovea_rgb444 ? "RGB 4:4:4 (24-bit)" : "NV12 4:2:0 (12-bit)", cfg.fovea_rgb444 ? 1.0f : 0.0f, 32, 33, true},
		        {"RAW Fovea Debug Box", cfg.fovea_debug_box ? "ON (Highlight)" : "OFF", cfg.fovea_debug_box ? 1.0f : 0.0f, 34, 35, true},
		        {"Parafoveal Warp (FFR)", cfg.fovea_warp ? "ON (3.4x Ring)" : "OFF (Linear)", cfg.fovea_warp ? 1.0f : 0.0f, 36, 37, true},
		        {"RAW Fovea Feather", b_fth, cfg.fovea_feather / 64.0f, 14, 15, true},
		        {"CSF Nyquist (VR)", b_cpd, (cfg.cpd_nyquist - 8.0f) / 40.0f, 16, 17, true},
		        {"Chroma CSF Scale", b_chr, (cfg.chroma_cpd_scale - 0.5f) / 2.5f, 18, 19, true},
		        {"User IPD", b_ipd, (cfg.ipd_mm - 55.0f) / 20.0f, 20, 21, true},
		        {"Capture FOV", b_fov, (cfg.fov_deg - 90.0f) / 30.0f, 22, 23, true},
		        {"VR Performance HUD", cfg.perf_overlay ? "ON (Lower FOV)" : "OFF", cfg.perf_overlay ? 1.0f : 0.0f, 30, 31, true},
		        {"Transport Mode", cfg.tcp_only ? "TCP-Only (Lossless)" : "UDP (Low Latency)", cfg.tcp_only ? 1.0f : 0.0f, 24, 25, false},
		        {"Eye Resolution", b_res, (cfg.eye_width - 2560.0f) / 2048.0f, 26, 27, false},
		        {"Refresh Rate", b_hz, (cfg.refresh_hz - 72.0f) / 48.0f, 28, 29, false},
		};

		int y = 114;
		constexpr int row_h = 54;
		for (const auto & row: rows)
		{
			fill_round_rect({24, y, kCanvasW - 24, y + row_h - 6}, 12, RGB(24, 30, 44), RGB(40, 52, 74));
			draw_text(row.name, {42, y, 300, y + row_h - 6}, font_label, RGB(230, 236, 245));
			draw_text(row.live ? "LIVE" : "RESTART", {302, y, 390, y + row_h - 6}, font_small,
			          row.live ? RGB(80, 220, 140) : RGB(240, 180, 80), DT_CENTER | DT_VCENTER | DT_SINGLELINE);

			// Progress bar
			RECT bar{404, y + 18, 674, y + 30};
			fill_round_rect(bar, 6, RGB(14, 18, 28), RGB(50, 64, 88));
			float f = std::clamp(row.frac, 0.0f, 1.0f);
			int fill_w = static_cast<int>((bar.right - bar.left) * f);
			if (fill_w > 4)
				fill_round_rect({bar.left, bar.top, bar.left + fill_w, bar.bottom}, 6, RGB(56, 178, 245), RGB(56, 178, 245));

			draw_text(row.val.c_str(), {686, y, 864, y + row_h - 6}, font_label, RGB(245, 250, 255), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

			RECT b_dec{880, y + 6, 932, y + row_h - 12};
			RECT b_inc{942, y + 6, 994, y + row_h - 12};
			fill_round_rect(b_dec, 10, hover_id == row.dec_id ? RGB(70, 110, 165) : RGB(38, 50, 74), RGB(80, 110, 155));
			fill_round_rect(b_inc, 10, hover_id == row.inc_id ? RGB(70, 110, 165) : RGB(38, 50, 74), RGB(80, 110, 155));
			draw_text("-", b_dec, font_title, RGB(255, 255, 255), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			draw_text("+", b_inc, font_title, RGB(255, 255, 255), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			buttons.push_back({b_dec, row.dec_id});
			buttons.push_back({b_inc, row.inc_id});

			y += row_h;
		}

		// Footer: Reset button + hint
		RECT reset_r{24, kCanvasH - 68, 240, kCanvasH - 22};
		fill_round_rect(reset_r, 12, hover_id == 99 ? RGB(175, 58, 58) : RGB(120, 42, 48), RGB(210, 90, 95));
		draw_text("Reset Defaults", reset_r, font_label, RGB(255, 240, 240), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		buttons.push_back({reset_r, 99});

		draw_text("LIVE settings hot-apply in <0.5s. RESTART settings apply next SteamVR launch.",
		          {260, kCanvasH - 66, kCanvasW - 24, kCanvasH - 22}, font_small, RGB(160, 175, 198), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

		// Force opaque alpha channel (GDI leaves alpha = 0 on text/fills)
		for (size_t i = 3; i < size_t(kCanvasW) * kCanvasH * 4; i += 4)
			dib_bits[i] = 255;

		if (vr_ready && d3d_ctx && tex && vr::VROverlay())
		{
			d3d_ctx->UpdateSubresource(tex, 0, nullptr, dib_bits, kCanvasW * 4, 0);
			vr::Texture_t ov_tex{tex, vr::TextureType_DirectX, vr::ColorSpace_Auto};
			vr::VROverlay()->SetOverlayTexture(overlay, &ov_tex);
		}
		if (hwnd && IsWindowVisible(hwnd))
			InvalidateRect(hwnd, nullptr, FALSE);
		dirty = false;
	}

	void handle_click(int id)
	{
		static constexpr uint32_t kResWPresets[] = {2560, 3072, 3520, 3840, 4224, 4608};
		static constexpr uint32_t kResHPresets[] = {2048, 2432, 2816, 3072, 3392, 3648};
		static constexpr float kHzPresets[] = {72.0f, 90.0f, 120.0f};
		switch (id)
		{
			case 10: cfg.bitrate_mbps = std::max<uint32_t>(20, cfg.bitrate_mbps - 10); break;
			case 11: cfg.bitrate_mbps = std::min<uint32_t>(600, cfg.bitrate_mbps + 10); break;
			case 12: cfg.fovea_raw_size = (cfg.fovea_raw_size >= 64) ? (cfg.fovea_raw_size - 64) : 0; break;
			case 13: cfg.fovea_raw_size = std::min<uint16_t>(768, cfg.fovea_raw_size + 64); break;
			case 14: cfg.fovea_feather = (cfg.fovea_feather >= 4) ? (cfg.fovea_feather - 4) : 0; break;
			case 15: cfg.fovea_feather = std::min<uint16_t>(64, cfg.fovea_feather + 4); break;
			case 16: cfg.cpd_nyquist = std::max(8.0f, cfg.cpd_nyquist - 2.0f); break;
			case 17: cfg.cpd_nyquist = std::min(48.0f, cfg.cpd_nyquist + 2.0f); break;
			case 18: cfg.chroma_cpd_scale = std::max(0.5f, cfg.chroma_cpd_scale - 0.25f); break;
			case 19: cfg.chroma_cpd_scale = std::min(3.0f, cfg.chroma_cpd_scale + 0.25f); break;
			case 20: cfg.ipd_mm = std::max(55.0f, cfg.ipd_mm - 0.5f); break;
			case 21: cfg.ipd_mm = std::min(75.0f, cfg.ipd_mm + 0.5f); break;
			case 22: cfg.fov_deg = std::max(90.0f, cfg.fov_deg - 2.0f); break;
			case 23: cfg.fov_deg = std::min(120.0f, cfg.fov_deg + 2.0f); break;
			case 24:
			case 25: cfg.tcp_only = !cfg.tcp_only; break;
			case 32:
			case 33: cfg.fovea_rgb444 = !cfg.fovea_rgb444; break;
			case 34:
			case 35: cfg.fovea_debug_box = !cfg.fovea_debug_box; break;
			case 36:
			case 37: cfg.fovea_warp = !cfg.fovea_warp; break;
			case 30:
			case 31:
				cfg.perf_overlay = !cfg.perf_overlay;
				if (perf_overlay != vr::k_ulOverlayHandleInvalid && vr::VROverlay())
				{
					if (cfg.perf_overlay)
						vr::VROverlay()->ShowOverlay(perf_overlay);
					else
						vr::VROverlay()->HideOverlay(perf_overlay);
				}
				break;
			case 26:
			case 27: {
				int idx = 2;
				for (int i = 0; i < 6; ++i)
					if (kResWPresets[i] == cfg.eye_width) idx = i;
				idx = std::clamp(idx + (id == 27 ? 1 : -1), 0, 5);
				cfg.eye_width = kResWPresets[idx];
				cfg.eye_height = kResHPresets[idx];
				break;
			}
			case 28:
			case 29: {
				int idx = 1;
				for (int i = 0; i < 3; ++i)
					if (std::abs(kHzPresets[i] - cfg.refresh_hz) < 1.0f) idx = i;
				idx = std::clamp(idx + (id == 29 ? 1 : -1), 0, 2);
				cfg.refresh_hz = kHzPresets[idx];
				break;
			}
			case 99:
				cfg = wivrn_win::StreamerConfig{};
				if (perf_overlay != vr::k_ulOverlayHandleInvalid && vr::VROverlay())
					vr::VROverlay()->ShowOverlay(perf_overlay);
				break;
			default: return;
		}
		write_vr_settings(cfg);
		dirty = true;
	}

	int hit_test_topdown(float x, float y) const
	{
		const LONG px = static_cast<LONG>(x);
		const LONG py = static_cast<LONG>(y);
		for (const auto & b: buttons)
		{
			if (px >= b.rect.left && px <= b.rect.right && py >= b.rect.top && py <= b.rect.bottom)
				return b.id;
		}
		return -1;
	}

	int hit_test(float x, float y) const
	{
		// OpenVR overlay mouse Y=0 is bottom; flip to top-down canvas coordinates
		return hit_test_topdown(x, float(kCanvasH) - y);
	}

	void render_perf_hud()
	{
		if (!cfg.perf_overlay || perf_overlay == vr::k_ulOverlayHandleInvalid || !perf_dc || !perf_bits)
			return;

		wivrn_win::LiveStatsData st{};
		const bool has_stats = stats_reader.read(st);
		const bool live = has_stats && st.connected && (GetTickCount64() - st.last_update_ms < 2000);

		enc_history[enc_hist_idx] = live ? st.encode_ms : 0.0f;
		enc_hist_idx = (enc_hist_idx + 1) % enc_history.size();

		// Clear card background
		RECT bg{0, 0, kPerfW, kPerfH};
		HBRUSH brBg = CreateSolidBrush(RGB(12, 16, 26));
		FillRect(perf_dc, &bg, brBg);
		DeleteObject(brBg);

		// Rounded border
		HBRUSH brCard = CreateSolidBrush(RGB(18, 24, 38));
		HPEN penCard = CreatePen(PS_SOLID, 2, live ? RGB(56, 198, 255) : RGB(120, 90, 50));
		HGDIOBJ oldB = SelectObject(perf_dc, brCard);
		HGDIOBJ oldP = SelectObject(perf_dc, penCard);
		RoundRect(perf_dc, 4, 4, kPerfW - 4, kPerfH - 4, 20, 20);
		SelectObject(perf_dc, oldB);
		SelectObject(perf_dc, oldP);
		DeleteObject(brCard);
		DeleteObject(penCard);

		auto draw_p = [&](const char * txt, RECT r, HFONT f, COLORREF c, UINT fmt = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
			SelectObject(perf_dc, f);
			SetTextColor(perf_dc, c);
			SetBkMode(perf_dc, TRANSPARENT);
			DrawTextA(perf_dc, txt, -1, &r, fmt);
		};

		char hdr[96];
		std::snprintf(hdr, sizeof(hdr), "PYROWAVE VR  |  %s  |  %s",
		              live ? "LIVE" : "WAITING",
		              (has_stats ? st.tcp_only : cfg.tcp_only) ? "TCP" : "UDP");
		draw_p(hdr, {18, 10, kPerfW - 18, 34}, font_small, live ? RGB(90, 235, 160) : RGB(245, 185, 80));

		char l1[128], l2[128], l3[128];
		const COLORREF fps_col = (st.fps >= 85.0f) ? RGB(90, 235, 160) : (st.fps >= 60.0f ? RGB(245, 200, 80) : RGB(245, 95, 95));
		const COLORREF enc_col = (st.encode_ms <= 4.0f) ? RGB(90, 235, 160) : (st.encode_ms <= 8.0f ? RGB(245, 200, 80) : RGB(245, 95, 95));
		std::snprintf(l1, sizeof(l1), "%.1f fps", live ? st.fps : 0.0f);
		std::snprintf(l2, sizeof(l2), "Enc %.2f ms  |  Pres %.2f ms", live ? st.encode_ms : 0.0f, live ? st.present_ms : 0.0f);
		const float tot_mbps = live ? st.total_mbps : 0.0f;
		const float p_mbps = live ? st.periph_mbps : 0.0f;
		const float f_mbps = live ? st.raw_fovea_mbps : 0.0f;
		const float denom = std::max(tot_mbps, 0.1f);
		const int p_pct = live ? static_cast<int>(std::round((p_mbps / denom) * 100.0f)) : 0;
		const int f_pct = live ? (100 - p_pct) : 0;

		std::snprintf(l3, sizeof(l3), "Total: %.0f Mbps  |  Fovea %ux%u (%s)",
		              tot_mbps,
		              has_stats ? st.fovea_raw_size : cfg.fovea_raw_size,
		              has_stats ? st.fovea_raw_size : cfg.fovea_raw_size,
		              cfg.fovea_rgb444 ? "RGB 4:4:4" : "NV12");

		draw_p(l1, {18, 34, 175, 68}, font_hud_big, live ? fps_col : RGB(150, 160, 180));
		draw_p(l2, {180, 40, kPerfW - 18, 66}, font_small, live ? enc_col : RGB(150, 160, 180), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
		draw_p(l3, {18, 70, kPerfW - 18, 92}, font_small, RGB(210, 228, 248));

		// Peripheral vs. RAW Fovea bandwidth split labels + stacked bar
		char l_periph[64], l_fovea[64];
		std::snprintf(l_periph, sizeof(l_periph), "Periph: %.0f Mbps (%d%%)", p_mbps, p_pct);
		std::snprintf(l_fovea, sizeof(l_fovea), "RAW Fovea: %.0f Mbps (%d%%)", f_mbps, f_pct);
		draw_p(l_periph, {18, 94, kPerfW / 2, 114}, font_small, RGB(56, 198, 255));
		draw_p(l_fovea, {kPerfW / 2, 94, kPerfW - 18, 114}, font_small, RGB(52, 235, 140), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

		RECT split_bg{18, 118, kPerfW - 18, 134};
		HBRUSH sbr = CreateSolidBrush(RGB(10, 14, 22));
		FillRect(perf_dc, &split_bg, sbr);
		DeleteObject(sbr);

		const int sw = split_bg.right - split_bg.left;
		if (live && tot_mbps > 0.1f)
		{
			const int pw = std::clamp(static_cast<int>(sw * (p_mbps / denom)), 0, sw);
			if (pw > 0)
			{
				RECT pr{split_bg.left, split_bg.top, split_bg.left + pw, split_bg.bottom};
				HBRUSH pbr = CreateSolidBrush(RGB(56, 198, 255));
				FillRect(perf_dc, &pr, pbr);
				DeleteObject(pbr);
			}
			if (pw < sw)
			{
				RECT fr{split_bg.left + pw, split_bg.top, split_bg.right, split_bg.bottom};
				HBRUSH fbr = CreateSolidBrush(RGB(52, 235, 140));
				FillRect(perf_dc, &fr, fbr);
				DeleteObject(fbr);
			}
		}

		// 60-frame encode-time sparkline (0..11.1 ms = 90 Hz budget)
		RECT gbox{18, 144, kPerfW - 18, kPerfH - 14};
		HBRUSH gbr = CreateSolidBrush(RGB(10, 14, 22));
		FillRect(perf_dc, &gbox, gbr);
		DeleteObject(gbr);

		HPEN penBar = CreatePen(PS_SOLID, 2, RGB(56, 198, 255));
		HPEN oldPen = static_cast<HPEN>(SelectObject(perf_dc, penBar));
		const int gw = gbox.right - gbox.left;
		const int gh = gbox.bottom - gbox.top;
		for (size_t i = 0; i < enc_history.size(); ++i)
		{
			const float ms = enc_history[(enc_hist_idx + i) % enc_history.size()];
			const float frac = std::clamp(ms / 11.1f, 0.0f, 1.0f);
			const int x = gbox.left + static_cast<int>((i * gw) / enc_history.size());
			const int y_top = gbox.bottom - static_cast<int>(frac * gh);
			MoveToEx(perf_dc, x, gbox.bottom, nullptr);
			LineTo(perf_dc, x, y_top);
		}
		SelectObject(perf_dc, oldPen);
		DeleteObject(penBar);

		for (size_t i = 3; i < size_t(kPerfW) * kPerfH * 4; i += 4)
			perf_bits[i] = 225;

		d3d_ctx->UpdateSubresource(perf_tex, 0, nullptr, perf_bits, kPerfW * 4, 0);
		vr::Texture_t pt{perf_tex, vr::TextureType_DirectX, vr::ColorSpace_Auto};
		vr::VROverlay()->SetOverlayTexture(perf_overlay, &pt);
	}

	void run()
	{
		auto last_hud = std::chrono::steady_clock::now();
		while (running)
		{
			MSG msg{};
			while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
			{
				if (msg.message == WM_QUIT)
					running = false;
				TranslateMessage(&msg);
				DispatchMessageA(&msg);
			}

			if (vr_ready)
			{
				vr::VREvent_t ev{};
				while (vr::VRSystem() && vr::VRSystem()->PollNextEvent(&ev, sizeof(ev)))
				{
					if (ev.eventType == vr::VREvent_Quit)
					{
						vr::VRSystem()->AcknowledgeQuit_Exiting();
						running = false;
					}
				}

				auto * ov = vr::VROverlay();
				while (ov && ov->PollNextOverlayEvent(overlay, &ev, sizeof(ev)))
				{
					if (ev.eventType == vr::VREvent_MouseMove)
					{
						int h = hit_test(ev.data.mouse.x, ev.data.mouse.y);
						if (h != hover_id)
						{
							hover_id = h;
							dirty = true;
						}
					}
					else if (ev.eventType == vr::VREvent_MouseButtonUp)
					{
						int h = hit_test(ev.data.mouse.x, ev.data.mouse.y);
						if (h >= 0)
							handle_click(h);
					}
					else if (ev.eventType == vr::VREvent_OverlayShown)
					{
						cfg = read_vr_settings();
						dirty = true;
					}
				}

				const auto now = std::chrono::steady_clock::now();
				if (now - last_hud >= std::chrono::milliseconds(100))
				{
					last_hud = now;
					render_perf_hud();
				}
			}

			if (dirty)
			{
				bool visible = (hwnd && IsWindowVisible(hwnd)) ||
				               (vr_ready && vr::VROverlay() && vr::VROverlay()->IsOverlayVisible(overlay));
				if (visible)
					render();
			}

			std::this_thread::sleep_for(std::chrono::milliseconds(16));
		}
	}
};

} // namespace

int WINAPI WinMain(HINSTANCE hinst, HINSTANCE, LPSTR, int)
{
	OverlayApp app;
	if (!app.init(hinst))
		return 1;
	app.render();
	app.run();
	app.shutdown();
	return 0;
}
