#!/usr/bin/env bash
# WiVRn PyroWave VR — One-Line Pre-Built Installer for Steam Frame (Linux ARM64)
# No compiler, no SSH, no root, survives SteamOS updates!
#
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/FPSLynxxx/WindowsWivrnPyrowaveRaw/master/tools/install-frame.sh | bash

set -euo pipefail

REPO="FPSLynxxx/WindowsWivrnPyrowaveRaw"
URL="https://github.com/${REPO}/releases/latest/download/WiVRn-PyroWave-SteamFrame-ARM64-AIO.tar.gz"
INSTALLER_URL="https://raw.githubusercontent.com/${REPO}/master/tools/install-frame.sh"
INSTALL_DIR="${HOME}/.local/share/wivrn-pyrowave"
BIN_DIR="${HOME}/.local/bin"
APP_DIR="${HOME}/.local/share/applications"

echo "============================================================"
echo " WiVRn PyroWave VR — Steam Frame Pre-Built Installer"
echo "============================================================"
echo "[1/4] Downloading latest pre-built ARM64 bundle..."
TMP_TGZ="$(mktemp /tmp/wivrn-pyrowave-XXXXXX.tar.gz)"
trap 'rm -f "$TMP_TGZ"' EXIT
curl -fsSL -o "$TMP_TGZ" "$URL"

echo "[2/4] Installing into ${INSTALL_DIR} (no root required)..."
rm -rf "$INSTALL_DIR"
mkdir -p "$INSTALL_DIR" "$BIN_DIR" "$APP_DIR"
tar -xzf "$TMP_TGZ" -C "$INSTALL_DIR"
chmod +x "${INSTALL_DIR}/bin/"* "${INSTALL_DIR}/steamframe-aio.sh" 2>/dev/null || true

rm -f "${BIN_DIR}/wivrn-pyrowave" "${BIN_DIR}/wivrn"
cat > "${BIN_DIR}/wivrn-pyrowave" <<EOF
#!/usr/bin/env bash
if [[ "\${1:-}" == "--update" ]]; then
  echo "Updating WiVRn PyroWave VR from GitHub Releases..."
  exec bash -c 'curl -fsSL "${INSTALLER_URL}" | bash'
fi
export LD_LIBRARY_PATH="${INSTALL_DIR}/lib:\${LD_LIBRARY_PATH:-}"
export XDG_DATA_DIRS="${INSTALL_DIR}/share:\${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
export WIVRN_AUTOCONNECT="\${WIVRN_AUTOCONNECT:-1}"
exec "${INSTALL_DIR}/bin/wivrn" "\$@"
EOF
chmod +x "${BIN_DIR}/wivrn-pyrowave"
ln -sf "${BIN_DIR}/wivrn-pyrowave" "${BIN_DIR}/wivrn"

echo "[3/4] Creating Desktop launcher..."
cat > "${APP_DIR}/wivrn-pyrowave.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=WiVRn PyroWave VR
Comment=Ultra-low-latency PyroWave Wavelet + RAW Fovea VR Client
Exec=${BIN_DIR}/wivrn-pyrowave
Terminal=false
Categories=Game;Utility;
EOF

echo "[4/4] Adding 'WiVRn PyroWave VR' to Steam Gaming Mode (shortcuts.vdf)..."
if pgrep -x steam >/dev/null 2>&1; then
  echo "  Note: Steam is currently running (it keeps shortcuts.vdf in memory and may overwrite edits on exit)."
  echo "  To add to Gaming Mode cleanly: exit Steam (or right-click 'WiVRn PyroWave VR' in Desktop Mode -> Add to Steam)."
elif command -v python3 >/dev/null 2>&1; then
  python3 - "${BIN_DIR}/wivrn-pyrowave" "${INSTALL_DIR}" <<'PYEOF' || true
import glob, os, struct, sys, zlib

exe_path, start_dir = sys.argv[1], sys.argv[2]
app_name = "WiVRn PyroWave VR"
userdata_dirs = glob.glob(os.path.expanduser("~/.local/share/Steam/userdata/*/config")) + \
                glob.glob(os.path.expanduser("~/.steam/steam/userdata/*/config"))
seen = set()
added = 0

def kv_str(k, v):
    return b"\x01" + k.encode() + b"\x00" + v.encode() + b"\x00"

def kv_u32(k, v):
    return b"\x02" + k.encode() + b"\x00" + struct.pack("<I", v & 0xFFFFFFFF)

for cfg_dir in userdata_dirs:
    real = os.path.realpath(cfg_dir)
    if real in seen or not os.path.isdir(real):
        continue
    seen.add(real)
    vdf_path = os.path.join(real, "shortcuts.vdf")
    data = open(vdf_path, "rb").read() if os.path.exists(vdf_path) else b"\x00shortcuts\x00\x08\x08"
    if app_name.encode() in data or exe_path.encode() in data:
        continue
    # Find next numeric shortcut index
    idx = 0
    while (b"\x00" + str(idx).encode() + b"\x00") in data:
        idx += 1
    appid = (zlib.crc32((exe_path + app_name).encode()) | 0x80000000) & 0xFFFFFFFF
    entry = (
        b"\x00" + str(idx).encode() + b"\x00" +
        kv_u32("appid", appid) +
        kv_str("AppName", app_name) +
        kv_str("Exe", f'"{exe_path}"') +
        kv_str("StartDir", f'"{start_dir}"') +
        kv_str("icon", "") +
        kv_str("ShortcutPath", "") +
        kv_str("LaunchOptions", "") +
        kv_u32("IsHidden", 0) +
        kv_u32("AllowDesktopConfig", 1) +
        kv_u32("AllowOverlay", 1) +
        kv_u32("OpenVR", 1) +
        kv_u32("Devkit", 0) +
        b"\x00tags\x00\x08" +
        b"\x08"
    )
    if data.endswith(b"\x08\x08"):
        new_data = data[:-2] + entry + b"\x08\x08"
    else:
        new_data = b"\x00shortcuts\x00" + entry + b"\x08\x08"
    with open(vdf_path, "wb") as f:
        f.write(new_data)
    added += 1

if added:
    print(f"  Added '{app_name}' to {added} Steam Gaming Mode profile(s)! (Restart Steam to see it.)")
else:
    print("  Steam Gaming Mode shortcut already present (or Steam userdata not initialized yet).")
PYEOF
fi

echo ""
echo "============================================================"
echo " DONE! WiVRn PyroWave VR installed to ${BIN_DIR}/wivrn-pyrowave"
echo " - Launch now:      ~/.local/bin/wivrn-pyrowave"
echo " - Self-update:     ~/.local/bin/wivrn-pyrowave --update"
echo " - Gaming Mode:     Look for 'WiVRn PyroWave VR' in Non-Steam Games!"
echo " Your Windows PC running SteamVR will auto-appear via mDNS."
echo "============================================================"
