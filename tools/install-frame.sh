#!/usr/bin/env bash
# WiVRn PyroWave VR — One-Line Pre-Built Installer for Steam Frame (Linux ARM64)
# No compiler, no SSH, no root, survives SteamOS updates!
#
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/FPSLynxxx/WindowsWivrnPyrowaveRaw/master/tools/install-frame.sh | bash

set -euo pipefail

REPO="FPSLynxxx/WindowsWivrnPyrowaveRaw"
URL="https://github.com/${REPO}/releases/latest/download/WiVRn-PyroWave-SteamFrame-ARM64-AIO.tar.gz"
INSTALL_DIR="${HOME}/.local/share/wivrn-pyrowave"
BIN_DIR="${HOME}/.local/bin"
APP_DIR="${HOME}/.local/share/applications"

echo "============================================================"
echo " WiVRn PyroWave VR — Steam Frame Pre-Built Installer"
echo "============================================================"
echo "[1/3] Downloading latest pre-built ARM64 bundle..."
TMP_TGZ="$(mktemp /tmp/wivrn-pyrowave-XXXXXX.tar.gz)"
trap 'rm -f "$TMP_TGZ"' EXIT
curl -fsSL -o "$TMP_TGZ" "$URL"

echo "[2/3] Installing into ${INSTALL_DIR} (no root required)..."
rm -rf "$INSTALL_DIR"
mkdir -p "$INSTALL_DIR" "$BIN_DIR" "$APP_DIR"
tar -xzf "$TMP_TGZ" -C "$INSTALL_DIR"
chmod +x "${INSTALL_DIR}/bin/"* "${INSTALL_DIR}/steamframe-aio.sh" 2>/dev/null || true

rm -f "${BIN_DIR}/wivrn-pyrowave" "${BIN_DIR}/wivrn"
cat > "${BIN_DIR}/wivrn-pyrowave" <<EOF
#!/usr/bin/env bash
export LD_LIBRARY_PATH="${INSTALL_DIR}/lib:\${LD_LIBRARY_PATH:-}"
exec "${INSTALL_DIR}/bin/wivrn" "\$@"
EOF
chmod +x "${BIN_DIR}/wivrn-pyrowave"
ln -sf "${BIN_DIR}/wivrn-pyrowave" "${BIN_DIR}/wivrn"

echo "[3/3] Creating Desktop & Gaming Mode launcher..."
cat > "${APP_DIR}/wivrn-pyrowave.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=WiVRn PyroWave VR
Comment=Ultra-low-latency PyroWave Wavelet + RAW Fovea VR Client
Exec=${BIN_DIR}/wivrn-pyrowave
Terminal=false
Categories=Game;Utility;
EOF

echo ""
echo "============================================================"
echo " DONE! WiVRn PyroWave VR installed to ${BIN_DIR}/wivrn-pyrowave"
echo " - Run from terminal:  ~/.local/bin/wivrn-pyrowave"
echo " - Gaming Mode tip:    In Desktop Mode, right-click"
echo "                       'WiVRn PyroWave VR' -> Add to Steam!"
echo " Your Windows PC running SteamVR will auto-appear via mDNS."
echo "============================================================"
