#!/usr/bin/env bash
# WiVRn PyroWave VR — Steam Frame (ARM64) & Linux (x86_64) AIO Installer / Uninstaller / Config Tool
# Usage:
#   ./steamframe-aio.sh                 # Interactive menu
#   ./steamframe-aio.sh install         # Install into ~/.local (no root needed on Steam Frame / SteamOS)
#   ./steamframe-aio.sh install --system# Install system-wide into /usr/local (requires sudo)
#   ./steamframe-aio.sh uninstall       # Remove installed binaries, libraries & desktop entries
#   ./steamframe-aio.sh config          # View / edit ~/.config/wivrn/config.json
#   ./steamframe-aio.sh status          # Show Vulkan, PyroWave lib, binaries & running processes

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${HOME}/.local"
USE_SUDO=""
CONFIG_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/wivrn"
CONFIG_FILE="${CONFIG_DIR}/config.json"

for arg in "$@"; do
  if [[ "$arg" == "--system" ]]; then
    PREFIX="/usr/local"
    USE_SUDO="sudo"
  fi
done

ensure_config() {
  mkdir -p "$CONFIG_DIR"
  if [[ ! -f "$CONFIG_FILE" ]]; then
    cat > "$CONFIG_FILE" <<'EOF'
{
  "bitrate": 150000000,
  "encoder": {
    "encoder": "pyrowave",
    "codec": "pyrowave",
    "width": 1.0,
    "height": 1.0,
    "offset_x": 0.0,
    "offset_y": 0.0,
    "options": {
      "fovea_raw_size": "256",
      "fovea_feather": "16",
      "cpd_nyquist": "22.00",
      "chroma_cpd_scale": "1.25",
      "fovea_debug_box": "0"
    }
  }
}
EOF
  fi
}

do_install() {
  echo "=== Installing WiVRn PyroWave into ${PREFIX} ==="
  $USE_SUDO mkdir -p "${PREFIX}/bin" "${PREFIX}/lib" "${PREFIX}/share/applications"

  local installed=0
  for bin in wivrn-server wivrn-ctl wivrn wivrn-dashboard; do
    for src in "${SCRIPT_DIR}/bin/${bin}" "${SCRIPT_DIR}/${bin}" "${SCRIPT_DIR}/build-server/server/${bin}" "${SCRIPT_DIR}/build-client/client/${bin}"; do
      if [[ -f "$src" ]]; then
        $USE_SUDO install -m 755 "$src" "${PREFIX}/bin/${bin}"
        echo "  Installed binary: ${PREFIX}/bin/${bin}"
        installed=$((installed + 1))
        break
      fi
    done
  done

  for lib in libpyrowave-shared-1.so libpyrowave-shared.so; do
    for src in "${SCRIPT_DIR}/lib/${lib}" "${SCRIPT_DIR}/${lib}" "${SCRIPT_DIR}/build-server/external/pyrowave-vr/${lib}" "${SCRIPT_DIR}/build-client/external/pyrowave-vr/${lib}"; do
      if [[ -f "$src" || -L "$src" ]]; then
        $USE_SUDO cp -av "$src" "${PREFIX}/lib/"
        installed=$((installed + 1))
        break
      fi
    done
  done

  if [[ $installed -eq 0 ]]; then
    echo "ERROR: No compiled binaries found next to steamframe-aio.sh."
    echo "Extract the GitHub Actions AIO tarball or build first (see AGENTS.md)."
    exit 1
  fi

  ensure_config

  if [[ -f "${PREFIX}/bin/wivrn" ]]; then
    cat <<EOF | $USE_SUDO tee "${PREFIX}/share/applications/wivrn-pyrowave.desktop" >/dev/null
[Desktop Entry]
Type=Application
Name=WiVRn PyroWave VR
Comment=Ultra-low-latency PyroWave Wavelet + RAW Fovea VR Client
Exec=env LD_LIBRARY_PATH=${PREFIX}/lib:\$LD_LIBRARY_PATH ${PREFIX}/bin/wivrn
Terminal=false
Categories=Game;Utility;
EOF
  fi

  echo "Install complete!"
  echo "Tip: Ensure '${PREFIX}/bin' is in PATH and '${PREFIX}/lib' is in LD_LIBRARY_PATH."
}

do_uninstall() {
  echo "=== Uninstalling WiVRn PyroWave from ${PREFIX} ==="
  pkill -x wivrn-server 2>/dev/null || true
  pkill -x wivrn 2>/dev/null || true

  for bin in wivrn-server wivrn-ctl wivrn wivrn-dashboard; do
    $USE_SUDO rm -f "${PREFIX}/bin/${bin}"
  done
  $USE_SUDO rm -f "${PREFIX}/lib/libpyrowave-shared-1.so" "${PREFIX}/lib/libpyrowave-shared.so"
  $USE_SUDO rm -f "${PREFIX}/share/applications/wivrn-pyrowave.desktop"

  echo "Removed binaries and libraries from ${PREFIX}."
  echo "Config kept at ${CONFIG_FILE} (delete manually if desired)."
}

do_config() {
  ensure_config
  if [[ $# -gt 0 ]]; then
    python3 - "$CONFIG_FILE" "$@" <<'PYEOF'
import json, sys
path = sys.argv[1]
with open(path, 'r') as f:
    cfg = json.load(f)
enc = cfg.setdefault('encoder', {})
if isinstance(enc, list):
    enc = enc[0]
opts = enc.setdefault('options', {})
for arg in sys.argv[2:]:
    if '=' in arg:
        k, v = arg.split('=', 1)
        if k == 'bitrate_mbps':
            cfg['bitrate'] = int(float(v) * 1_000_000)
        else:
            opts[k] = v
with open(path, 'w') as f:
    json.dump(cfg, f, indent=2)
print("Saved", path)
PYEOF
  fi
  echo "=== Current Config (${CONFIG_FILE}) ==="
  cat "$CONFIG_FILE"
}

do_status() {
  echo "=== WiVRn PyroWave Status (arch: $(uname -m)) ==="
  for bin in wivrn-server wivrn-ctl wivrn; do
    if [[ -x "${PREFIX}/bin/${bin}" ]]; then
      echo "  [OK] ${PREFIX}/bin/${bin}"
    else
      echo "  [--] ${PREFIX}/bin/${bin} not installed"
    fi
  done
  if [[ -f "${PREFIX}/lib/libpyrowave-shared-1.so" ]]; then
    echo "  [OK] ${PREFIX}/lib/libpyrowave-shared-1.so"
  else
    echo "  [--] libpyrowave-shared-1.so not found in ${PREFIX}/lib"
  fi
  command -v vulkaninfo >/dev/null 2>&1 && vulkaninfo --summary 2>/dev/null | grep -E "deviceName|apiVersion" | head -n 4 || true
  pgrep -a "wivrn" || echo "  No running wivrn processes."
}

show_menu() {
  while true; do
    echo ""
    echo "=============================================="
    echo "   WiVRn PyroWave VR — Steam Frame / Linux AIO"
    echo "=============================================="
    echo "  1) Install to ${PREFIX}"
    echo "  2) Uninstall from ${PREFIX}"
    echo "  3) View Current Config"
    echo "  4) Preset: Balanced (150 Mbps Periph + 256px RAW Fovea)"
    echo "  5) Preset: Sharp (250 Mbps Periph + 320px RAW Fovea + CSF 14)"
    echo "  6) Toggle RAW Fovea Debug Box ON"
    echo "  7) Toggle RAW Fovea Debug Box OFF"
    echo "  8) Status & Diagnostics"
    echo "  0) Exit"
    read -rp "Select option: " choice
    case "$choice" in
      1) do_install ;;
      2) do_uninstall ;;
      3) do_config ;;
      4) do_config bitrate_mbps=150 fovea_raw_size=256 fovea_feather=16 cpd_nyquist=22.00 ;;
      5) do_config bitrate_mbps=250 fovea_raw_size=320 fovea_feather=16 cpd_nyquist=14.00 ;;
      6) do_config fovea_debug_box=1 ;;
      7) do_config fovea_debug_box=0 ;;
      8) do_status ;;
      0) break ;;
      *) echo "Invalid option." ;;
    esac
  done
}

ACTION="${1:-menu}"
shift || true
case "$ACTION" in
  install)   do_install ;;
  uninstall) do_uninstall ;;
  config)    do_config "$@" ;;
  status)    do_status ;;
  menu)      show_menu ;;
  *)         echo "Usage: $0 {install|uninstall|config|status|menu} [--system]"; exit 1 ;;
esac
