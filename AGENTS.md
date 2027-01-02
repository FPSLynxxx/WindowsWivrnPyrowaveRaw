# WiVRn (+ PyroWave VR Port)

Local fork of [WiVRn/WiVRn](https://github.com/WiVRn/WiVRn) with **[webhead2oo9/pyrowave-vr](https://github.com/webhead2oo9/pyrowave-vr)** (ultra-low-latency Vulkan compute/fragment wavelet codec) integrated end-to-end across server, client (Steam Frame Linux ARM64, Linux Desktop, Android), protocol, and dashboard.

---

## PyroWave VR Integration Map

| Area | Files | Notes |
| :--- | :--- | :--- |
| **Vendored Library** | [external/pyrowave-vr](file:///D:/PiCode/WiVRn/external/pyrowave-vr) (`Granite @ 53090429` + `volk` + `vulkan-headers`) | Built as `pyrowave-shared` when `-DWIVRN_USE_PYROWAVE=ON` (default `ON`). |
| **Build & Config** | [CMakeLists.txt](file:///D:/PiCode/WiVRn/CMakeLists.txt), [common/wivrn_config.h.in](file:///D:/PiCode/WiVRn/common/wivrn_config.h.in), [server/CMakeLists.txt](file:///D:/PiCode/WiVRn/server/CMakeLists.txt), [client/CMakeLists.txt](file:///D:/PiCode/WiVRn/client/CMakeLists.txt) | `WIVRN_USE_PYROWAVE` option; links `pyrowave-shared` into both `wivrn-server` and `wivrn`. |
| **Protocol & UI** | [common/wivrn_packets.h](file:///D:/PiCode/WiVRn/common/wivrn_packets.h), [client/configuration.h](file:///D:/PiCode/WiVRn/client/configuration.h), [client/scenes/gui_settings.cpp](file:///D:/PiCode/WiVRn/client/scenes/gui_settings.cpp), [client/scenes/lobby_gui.cpp](file:///D:/PiCode/WiVRn/client/scenes/lobby_gui.cpp), [client/scenes/stream_gui.cpp](file:///D:/PiCode/WiVRn/client/scenes/stream_gui.cpp), [dashboard/settings.h](file:///D:/PiCode/WiVRn/dashboard/settings.h), [dashboard/settings.cpp](file:///D:/PiCode/WiVRn/dashboard/settings.cpp), [dashboard/qml/PyroWavePage.qml](file:///D:/PiCode/WiVRn/dashboard/qml/PyroWavePage.qml), [dashboard/qml/Main.qml](file:///D:/PiCode/WiVRn/dashboard/qml/Main.qml) | Adds `video_codec::pyrowave`, `headset_info_packet::pyrowave_options` (`fovea_raw_size=256`, `fovea_feather=16`, `cpd_nyquist=22.0`, `chroma_cpd_scale=1.25`, `fovea_debug_box=false`), `PYRX` v3 auto-sync frame headers, peripheral vs. RAW fovea bandwidth split display, and dedicated **PyroWave** submenus in both the Dashboard GUI (`PyroWavePage.qml`) and VR Headset GUI (`settings_pyrowave`). |
| **Server Encoder** | [video_encoder_pyrowave.h](file:///D:/PiCode/WiVRn/server/encoder/video_encoder_pyrowave.h), [video_encoder_pyrowave.cpp](file:///D:/PiCode/WiVRn/server/encoder/video_encoder_pyrowave.cpp), [encoder_settings.cpp](file:///D:/PiCode/WiVRn/server/encoder/encoder_settings.cpp), [video_encoder.cpp](file:///D:/PiCode/WiVRn/server/encoder/video_encoder.cpp) | GPU wavelet encode (`NV12` 8-bit & `YUV420P10` 10-bit), VR CSF defaults (`cpd_nyquist=22.0`, `chroma_cpd_scale=1.25`), dynamic per-frame exact bitrate control, intra-only (zero IDR stalls), `PYRW` packet framing. |
| **Client Decoder** | [pyrowave_decoder.h](file:///D:/PiCode/WiVRn/client/decoder/pyrowave_decoder.h), [pyrowave_decoder.cpp](file:///D:/PiCode/WiVRn/client/decoder/pyrowave_decoder.cpp), [reprojection.glsl](file:///D:/PiCode/WiVRn/client/shaders/reprojection.glsl), [stream.cpp](file:///D:/PiCode/WiVRn/client/scenes/stream.cpp), [stream_defoveator.cpp](file:///D:/PiCode/WiVRn/client/scenes/stream_defoveator.cpp), [decoder.cpp](file:///D:/PiCode/WiVRn/client/decoder/decoder.cpp) | **Async 1-deep latest-frame decode worker per eye** (keeps `network_thread` non-blocking for UDP), **exact rational Vulkan GLSL parafoveal unwarp** (`se = ((1+k)*s)/(1+k*s)`, `k=0.85`, 96-byte push constants) in `reprojection.glsl` (~0.1 ms on Adreno 750) matching the encoder inverse, swapchain clamping to runtime `maxImageRectWidth/Height` in `stream.cpp`, auto-selects mobile fragment iDWT path via `pyrowave_decoder_device_prefers_fragment_path`, 8-bit (`NV12`) & 10-bit (`P010`) + 24-bit RGB 4:4:4 RAW fovea output into WiVRn's Vulkan blit pool. |
| **Windows SteamVR Driver** | [windows-streamer/](file:///D:/PiCode/WiVRn/windows-streamer/) (`driver_wivrn_pyrowave.dll`, `libpyrowave-shared-1.dll`, [driver_main.cpp](file:///D:/PiCode/WiVRn/windows-streamer/src/driver_main.cpp), [net_transport.cpp](file:///D:/PiCode/WiVRn/windows-streamer/src/net_transport.cpp), [wivrn_protocol.cpp](file:///D:/PiCode/WiVRn/windows-streamer/src/wivrn_protocol.cpp), [mdns_advertiser.cpp](file:///D:/PiCode/WiVRn/windows-streamer/src/mdns_advertiser.cpp), [audio_capture.cpp](file:///D:/PiCode/WiVRn/windows-streamer/src/audio_capture.cpp), [vrcft_bridge.cpp](file:///D:/PiCode/WiVRn/windows-streamer/src/vrcft_bridge.cpp), [settingsschema.vrsettings](file:///D:/PiCode/WiVRn/windows-streamer/driver/resources/settings/settingsschema.vrsettings)) | 100% self-contained native Windows OpenVR `IVRVirtualDisplay` + `IVRWatchdogProvider` driver + Left/Right 6DOF Oculus Touch-compatible controllers (capacitive touch, 31-bone hand skeleton, velocities, haptics). **Native SteamVR Settings tab:** `settingsschema.vrsettings` renders **SteamVR → Settings → PyroWave VR** (no external settings EXE). **Dual-protocol auto-detection on TCP/UDP `9757`:** (1) **Full WiVRn Protocol v2** (`common/protocol_version.h`, multi-NIC `MdnsAdvertiser` advertising `_wivrn._tcp.local.` on all active Ethernet/Wi-Fi/6 GHz dongle interfaces as `[Direct]`/`[LAN]`, frozen per-frame rendered pose + shared `display_time` across L/R eyes, smooth `steady_clock` UDP shard pacer, explicit `has_eye_gaze` flag, live auto-sync of Hz, IPD, asymmetric FOV, `Prop_UserHeadToEyeDepthMeters_Float` + canted `SetDisplayEyeToHead` strictly after IPD, proximity, and HMD/controller battery, WASAPI loopback speaker + virtual mic sink, Babble/VRCFT OSC bridge on UDP `9759 -> 8888`, RGB 4:4:4 RAW fovea + GPU parafoveal warp); (2) **Apple Vision Pro direct mode** (88 B `HeadsetPose`, `WVRN` shards). |
| **AIO Install/Config & CI** | [windows-streamer/pyrowave_aio.ps1](file:///D:/PiCode/WiVRn/windows-streamer/pyrowave_aio.ps1), [windows-streamer/PyroWave-AIO.bat](file:///D:/PiCode/WiVRn/windows-streamer/PyroWave-AIO.bat), [windows-streamer/Deploy-To-SteamFrame.bat](file:///D:/PiCode/WiVRn/windows-streamer/Deploy-To-SteamFrame.bat), [tools/install-frame.sh](file:///D:/PiCode/WiVRn/tools/install-frame.sh), [tools/build-on-frame.sh](file:///D:/PiCode/WiVRn/tools/build-on-frame.sh), [.github/workflows/build-aio-releases.yml](file:///D:/PiCode/WiVRn/.github/workflows/build-aio-releases.yml) | Self-contained Windows SteamVR AIO installer (auto-detects SteamVR on any drive), 1-line Steam Frame ARM64 installer (`tools/install-frame.sh` with `--update` self-updater & recursive binary VDF `shortcuts.vdf` writer), and slimmed Steam Frame ARM64-only GitHub Actions release workflow (`releases/tag/latest`). |
| **Apple Vision Pro Client** | [apple-client/](file:///D:/PiCode/WiVRn/apple-client/) ([project.yml](file:///D:/PiCode/WiVRn/apple-client/project.yml), [PyroWaveAVPDecoder.mm](file:///D:/PiCode/WiVRn/apple-client/Sources/PyroWaveAVPDecoder.mm), [Shaders.metal](file:///D:/PiCode/WiVRn/apple-client/Sources/Shaders.metal), [VRStreamRenderer.swift](file:///D:/PiCode/WiVRn/apple-client/Sources/VRStreamRenderer.swift), [StreamClient.swift](file:///D:/PiCode/WiVRn/apple-client/Sources/StreamClient.swift), [build-visionos-client.yml](file:///D:/PiCode/WiVRn/.github/workflows/build-visionos-client.yml)) | Barebones native visionOS 2.0+ client (`CompositorServices` stereo 90 Hz Metal + `ARKit` `WorldTrackingProvider` 6DOF + fixed center RAW RGB 4:4:4 / NV12 Fovea + native asymmetric tangents & IPD sync) using `external/pyrowave-vr/metal/` directly on Apple Silicon GPU. Built via GitHub Actions `macos-15`, signed locally via `isidecli.exe`, pushed wirelessly via `pymobiledevice3 --remotepairing`. |

---

## Windows Build Commands (MSVC x64 + Vulkan SDK)

```powershell
# 1. Build PyroWave shared library
cmake -S external/pyrowave-vr -B windows-streamer/build-pyrowave -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build windows-streamer/build-pyrowave --target pyrowave-shared --parallel

# 2. Build SteamVR driver, settings overlay, and GPU self-test
cmake -S windows-streamer -B windows-streamer/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build windows-streamer/build --parallel

# 3. Verify & install to SteamVR
.\windows-streamer\build\pyrowave_streamer_test.exe
powershell -ExecutionPolicy Bypass -File .\windows-streamer\install_to_steamvr.ps1
```

## Linux / Steam Frame Build Commands

```bash
# One-command on-device Steam Frame / Linux build & install
./tools/build-on-frame.sh

# Linux Server (with PyroWave VR enabled)
cmake -B build-server -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWIVRN_BUILD_SERVER=ON -DWIVRN_BUILD_CLIENT=OFF -DWIVRN_USE_PYROWAVE=ON
cmake --build build-server

# Linux / Steam Frame Client (AArch64 or x86_64)
cmake -B build-client -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWIVRN_BUILD_SERVER=OFF -DWIVRN_BUILD_CLIENT=ON -DWIVRN_USE_PYROWAVE=ON
cmake --build build-client
```

## Notes
- **Hybrid RAW Fovea + PyroWave Peripheral:** Enabled by default (`fovea_raw_size=256`, `fovea_feather=16` per eye). Automatically tracks WiVRn's live per-frame `foveation_parameter` 1:1 gaze center (fixed or eye-tracked) and composites lossless RAW pixels over the PyroWave peripheral with a smooth cosine-feathered border and core bit reclamation. Set `"fovea_raw_size": "0"` to disable raw fovea and run pure PyroWave.
- **Dual-Protocol Auto-Detection on Port `9757`:** `NetTransport` peeks the first 13 TCP bytes on accept — stock WiVRn clients (`common/protocol_version.h`) automatically enter `WiVRnProtocolSession` (NV12 `PYRX` v3, live `EYE_GAZE`, Left/Right 6DOF controllers), while Apple Vision Pro clients enter direct 88 B `HeadsetPose` + `WVRN` shard mode (24-bit RGB 4:4:4 RAW fovea + parafoveal warp).
- Optional encoder tuning in `~/.config/wivrn/config.json`: `"options": { "fovea_raw_size": "256", "fovea_feather": "16", "cpd_nyquist": "22.0", "chroma_cpd_scale": "1.25", "fovea_debug_box": "0" }`.
