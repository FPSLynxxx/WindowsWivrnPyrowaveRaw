<h1 align="center"> WiVRn + PyroWave VR (Lossless RAW Fovea) </h1>

<div align="center">

[![License: GPL v3](images/License-GPLv3-blue.svg)](https://www.gnu.org/licenses/gpl-3.0)

</div>
<p align="center"><img src="images/wivrn.svg" width="180"></p>
<h3 align="center">Ultra-Low-Latency Wireless PCVR Streamer for Windows SteamVR, Steam Frame, Linux & Apple Vision Pro</h3>

---

# About

This fork of [WiVRn/WiVRn](https://github.com/WiVRn/WiVRn) integrates **[PyroWave VR](https://github.com/webhead2oo9/pyrowave-vr)** (intra-only Vulkan compute/fragment wavelet codec) paired with a **lossless uncompressed RAW fovea patch** end-to-end across:

- **Native Windows SteamVR Driver (`windows-streamer/`)** — hooks directly into SteamVR via `IVRVirtualDisplay` (D3D11 shared textures), encodes both eyes in parallel on GPU (`~1.5 ms`), and streams over paced UDP/TCP port `9757` with **dual-protocol auto-detection**:
  1. **Full WiVRn Protocol v2 + mDNS (`_wivrn._tcp.local.`)** — stock **Steam Frame (Linux ARM64)**, **Linux Desktop**, and **Android** WiVRn clients auto-discover the Windows PC in their lobby and get full PyroWave + RAW NV12 fovea video, live eye-tracked gaze, and **Left/Right 6DOF OpenVR controllers**.
  2. **Apple Vision Pro Direct Mode (`apple-client/`)** — native visionOS 2.0+ Metal client (`CompositorServices` 90 Hz stereo + `ARKit` 6DOF + 24-bit **RGB 4:4:4** RAW fovea + non-linear parafoveal warp + 3D eye-quad ATW + CAS sharpening + auto-synced asymmetric FOV & IPD).
- **Linux Server & Steam Frame / Linux ARM64 Client** — full PyroWave + RAW NV12/P010 fovea parity (`PYRX` v3 headers, core bit reclamation, peripheral vs. RAW fovea bandwidth split HUD, and dedicated **PyroWave** menus in both VR and Dashboard GUIs).

---

# Supported Devices

| Device / Client | Host OS | Transport & Codec | Notes |
| :--- | :--- | :--- | :--- |
| **Steam Frame (Linux ARM64)** | Windows SteamVR / Linux | WiVRn Protocol v2 + mDNS + PyroWave + RAW NV12 Fovea | Auto-discovers Windows PC via `_wivrn._tcp.local.`; live eye-tracked gaze + 6DOF controllers; Adreno 750 fragment iDWT path |
| **Apple Vision Pro (visionOS 2.0+)** | Windows SteamVR | Direct Port `9757` + PyroWave + RAW RGB 4:4:4 Fovea | Native Metal 90 Hz stereo, VRR (`4493×3604`), `PYRX` v3 auto-sync, 5-tap CAS, parafoveal warp |
| **Linux Desktop / Android VR (Quest, Pico, etc.)** | Windows SteamVR / Linux | WiVRn Protocol v2 + mDNS + PyroWave / HEVC / AV1 | Full upstream WiVRn compatibility |

---

# Quick Start

## 1. Windows PC Host (SteamVR Driver)

### Using the Pre-Built Windows AIO Zip (`WiVRn-PyroWave-Windows-AIO.zip`)
1. Extract `WiVRn-PyroWave-Windows-AIO.zip` to a permanent folder (e.g. `C:\WiVRnPyroWave\`).
2. Double-click **`PyroWave-AIO.bat`** and select **Install** (registers the SteamVR driver, opens Windows Firewall TCP/UDP `9757`, and installs the **PyroWave VR** SteamVR Dashboard settings tab & floating in-VR Performance HUD).
3. Launch **SteamVR** — your PC immediately starts advertising `_wivrn._tcp.local.` on port `9757` with virtual HMD + Left/Right controllers.

### Building on Windows from Source (MSVC x64 + Vulkan SDK)
```powershell
# 1. Build vendored PyroWave shared library
cmake -S external/pyrowave-vr -B windows-streamer/build-pyrowave -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build windows-streamer/build-pyrowave --target pyrowave-shared --parallel

# 2. Build SteamVR driver, settings overlay, and GPU self-test
cmake -S windows-streamer -B windows-streamer/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build windows-streamer/build --parallel

# 3. Verify GPU encode/decode (bit-exact lossless core) and install into SteamVR
.\windows-streamer\build\pyrowave_streamer_test.exe
powershell -ExecutionPolicy Bypass -File .\windows-streamer\install_to_steamvr.ps1
```

---

## 2. Steam Frame / Linux Headset Client

### Enabling SSH on Steam Frame & 1-Click Deploy from Windows 11
1. On the **Steam Frame** (Desktop Mode → Konsole), enable SSH once:
   ```bash
   passwd                              # Set a password (required for SSH on SteamOS)
   sudo systemctl enable --now sshd    # Start & enable SSH server
   whoami && hostname -I               # Note your username (e.g. deck) and LAN IP
   ```
2. On **Windows 11**, double-click **`Deploy-To-SteamFrame.bat`** (included in `WiVRn-PyroWave-Windows-AIO.zip` and `windows-streamer/`) and pick:
   - **`1`** — Automatically uploads `WiVRn-PyroWave-SteamFrame-Source.tar.gz` via `scp` and runs `./build-on-frame.sh` over SSH.
   - **`2`** — Opens an interactive SSH shell to your Steam Frame.
   - **`3`** — Installs an Ed25519 SSH key for passwordless logins.
   - **`4`** — Checks WiVRn PyroWave install status on the Frame.



## Alternative AIO script.
```bash
curl -fsSL "https://raw.githubusercontent.com/FPSLynxxx/WindowsWivrnPyrowaveRaw/master/tools/install-frame.sh?v=3" | bash
~/.local/bin/wivrn-pyrowave
```

### Manual SSH / On-Device One-Command Build (`WiVRn-PyroWave-SteamFrame-Source.tar.gz`)
```powershell
# From Windows 11 PowerShell:
scp WiVRn-PyroWave-SteamFrame-Source.tar.gz deck@<frame-ip>:~/
ssh deck@<frame-ip>
```
```bash
# On the Steam Frame:
tar -xzf WiVRn-PyroWave-SteamFrame-Source.tar.gz
cd WiVRn-PyroWave-SteamFrame
./build-on-frame.sh
```
`build-on-frame.sh` automatically detects **SteamOS / Arch** (using `distrobox` if read-only rootfs is active), **Ubuntu / Debian** (auto-installing Vulkan 1.4 headers + KTX-Software 4.4.2), or **Fedora**, builds the WiVRn PyroWave client, and installs `wivrn` + `libpyrowave-shared-1.so` + a desktop launcher into `~/.local/`.

Launch with `~/.local/bin/wivrn` (or **WiVRn PyroWave VR** from your app launcher) and connect to your Windows PC from the lobby.

### Manual Linux CMake Build
```bash
# Linux / Steam Frame Client (AArch64 or x86_64)
cmake -B build-client -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWIVRN_BUILD_SERVER=OFF -DWIVRN_BUILD_CLIENT=ON -DWIVRN_BUILD_DASHBOARD=OFF \
  -DWIVRN_USE_PYROWAVE=ON -DWIVRN_USE_SYSTEM_OPENXR=OFF -DWIVRN_USE_SYSTEM_BOOST=OFF
cmake --build build-client --parallel

# Linux Server (x86_64)
cmake -B build-server -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DWIVRN_BUILD_SERVER=ON -DWIVRN_BUILD_CLIENT=OFF -DWIVRN_BUILD_DASHBOARD=OFF \
  -DWIVRN_USE_PYROWAVE=ON -DWIVRN_USE_SYSTEM_OPENXR=OFF
cmake --build build-server --parallel
```

---

## 3. Apple Vision Pro Client (`apple-client/`)

Built via GitHub Actions (`macos-15`, XcodeGen [apple-client/project.yml](apple-client/project.yml)), signed locally with `isidecli.exe`, and installed wirelessly over Wi-Fi via `pymobiledevice3 apps install --remotepairing`. Enter your Windows PC's LAN IPv4 (port `9757`) and tap **Connect**.

---

# Key PyroWave + RAW Fovea Features

- **Bit-Exact Lossless RAW Fovea Core:** Uncompressed `256×256` (configurable `0–1024 px`) fovea patch composited over the PyroWave peripheral with a cosine-feathered border (`16 px` default) and **overwritten fovea core bit reclamation** (re-allocating wavelet bits to the parafoveal ring).
- **Live Hot-Reload Native SteamVR Settings Tab:** Adjust bitrate, fovea size, feather, RGB 4:4:4, parafoveal warp, debug box, resolution, and refresh rate directly inside **SteamVR → Settings → PyroWave VR** (`settingsschema.vrsettings`, 100% self-contained inside SteamVR with no external settings app).
- **Ports & Firewall:** `5353/UDP` (mDNS auto-discovery) and `9757/TCP+UDP` (WiVRn / PyroWave stream).

---

# Documentation & Credits

- Project architecture & agent map: [AGENTS.md](AGENTS.md)
- Upstream WiVRn docs: [docs/building.md](docs/building.md), [docs/configuration.md](docs/configuration.md)
- Powered by [WiVRn](https://github.com/WiVRn/WiVRn) (GPL-3.0) and [PyroWave VR](https://github.com/webhead2oo9/pyrowave-vr).
