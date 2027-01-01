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
| **Client Decoder** | [pyrowave_decoder.h](file:///D:/PiCode/WiVRn/client/decoder/pyrowave_decoder.h), [pyrowave_decoder.cpp](file:///D:/PiCode/WiVRn/client/decoder/pyrowave_decoder.cpp), [decoder.cpp](file:///D:/PiCode/WiVRn/client/decoder/decoder.cpp), [android_decoder.cpp](file:///D:/PiCode/WiVRn/client/decoder/android/android_decoder.cpp) | Auto-selects mobile fragment iDWT path via `pyrowave_decoder_device_prefers_fragment_path` (for Steam Frame Adreno 750 / Turnip), 8-bit (`NV12`) & 10-bit (`P010`) output into WiVRn's Vulkan blit pool. |
| **Windows SteamVR Driver** | [windows-streamer/](file:///D:/PiCode/WiVRn/windows-streamer/) (`driver_wivrn_pyrowave.dll`, `wivrn_pyrowave_settings.exe`, `libpyrowave-shared-1.dll`, [default.vrsettings](file:///D:/PiCode/WiVRn/windows-streamer/driver/resources/settings/default.vrsettings), [wivrn_pyrowave_settings.vrmanifest](file:///D:/PiCode/WiVRn/windows-streamer/driver/bin/win64/wivrn_pyrowave_settings.vrmanifest), [settings_overlay.cpp](file:///D:/PiCode/WiVRn/windows-streamer/src/settings_overlay.cpp), [live_stats.h](file:///D:/PiCode/WiVRn/windows-streamer/src/live_stats.h), [install_to_steamvr.ps1](file:///D:/PiCode/WiVRn/windows-streamer/install_to_steamvr.ps1)) | Native Windows OpenVR `IVRVirtualDisplay` driver capturing SteamVR D3D11 eye textures, parallel L/R encoding with PyroWave + `384×384` lossless RAW **RGB 4:4:4** (default, `frameFlags` bit 1) or NV12 Fovea (`PYRW` v2), native asymmetric FOV/IPD sync (88 B `HeadsetPose`, `frameFlags` bit 0), paced UDP/TCP (port `9757`), live hot-reloaded `vr::VRSettings()`, native SteamVR Dashboard Settings tab (`PyroWave VR`), and floating in-VR Performance HUD (`Local\WiVRnPyroWaveStatsV1`). |
| **AIO Install/Config & CI** | [windows-streamer/pyrowave_aio.ps1](file:///D:/PiCode/WiVRn/windows-streamer/pyrowave_aio.ps1), [windows-streamer/PyroWave-AIO.bat](file:///D:/PiCode/WiVRn/windows-streamer/PyroWave-AIO.bat), [tools/steamframe-aio.sh](file:///D:/PiCode/WiVRn/tools/steamframe-aio.sh), [.github/workflows/build-aio-releases.yml](file:///D:/PiCode/WiVRn/.github/workflows/build-aio-releases.yml) | Self-contained install/uninstall/config/status AIO tools for Windows SteamVR and Steam Frame / Linux, plus GitHub Actions workflow building `WiVRn-PyroWave-Windows-AIO.zip`, `WiVRn-PyroWave-Linux-x86_64-Server-AIO.tar.gz`, and `WiVRn-PyroWave-SteamFrame-ARM64-AIO.tar.gz`. |
| **Apple Vision Pro Client** | [apple-client/](file:///D:/PiCode/WiVRn/apple-client/) ([project.yml](file:///D:/PiCode/WiVRn/apple-client/project.yml), [PyroWaveAVPDecoder.mm](file:///D:/PiCode/WiVRn/apple-client/Sources/PyroWaveAVPDecoder.mm), [Shaders.metal](file:///D:/PiCode/WiVRn/apple-client/Sources/Shaders.metal), [VRStreamRenderer.swift](file:///D:/PiCode/WiVRn/apple-client/Sources/VRStreamRenderer.swift), [StreamClient.swift](file:///D:/PiCode/WiVRn/apple-client/Sources/StreamClient.swift), [build-visionos-client.yml](file:///D:/PiCode/WiVRn/.github/workflows/build-visionos-client.yml)) | Barebones native visionOS 2.0+ client (`CompositorServices` stereo 90 Hz Metal + `ARKit` `WorldTrackingProvider` 6DOF + fixed center RAW RGB 4:4:4 / NV12 Fovea + native asymmetric tangents & IPD sync) using `external/pyrowave-vr/metal/` directly on Apple Silicon GPU. Built via GitHub Actions `macos-15`, signed locally via `isidecli.exe`, pushed wirelessly via `pymobiledevice3 --remotepairing`. |

---

## Linux / Steam Frame Build Commands

```bash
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
- **Hybrid RAW Fovea + PyroWave Peripheral:** Enabled by default (`fovea_raw_size=384`, `fovea_feather=16` per eye, ~319 Mbps raw @ 90 Hz NV12). Automatically tracks WiVRn's live per-frame `foveation_parameter` 1:1 gaze center (fixed or eye-tracked) and composites lossless RAW pixels over the PyroWave peripheral with a smooth cosine-feathered border. Set `"fovea_raw_size": "0"` to disable raw fovea and run pure PyroWave.
- Optional encoder tuning in `~/.config/wivrn/config.json`: `"options": { "fovea_raw_size": "384", "fovea_feather": "16", "cpd_nyquist": "22.0", "chroma_cpd_scale": "1.25" }`.
