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

def parse_vdf(buf, pos=0):
    tbl = []
    n = len(buf)
    while pos < n:
        t = buf[pos]; pos += 1
        if t == 0x08:
            break
        end = buf.index(0, pos)
        key = buf[pos:end].decode("utf-8", "replace")
        pos = end + 1
        if t == 0x00:
            val, pos = parse_vdf(buf, pos)
            tbl.append((0x00, key, val))
        elif t == 0x01:
            vend = buf.index(0, pos)
            val = buf[pos:vend].decode("utf-8", "replace")
            pos = vend + 1
            tbl.append((0x01, key, val))
        elif t == 0x02:
            val = struct.unpack_from("<I", buf, pos)[0]
            pos += 4
            tbl.append((0x02, key, val))
        else:
            raise ValueError(f"Unknown binary VDF type {t:#x} at {pos-1}")
    return tbl, pos

def dump_vdf(tbl):
    out = bytearray()
    for t, key, val in tbl:
        kb = key.encode("utf-8") + b"\x00"
        if t == 0x00:
            out.append(0x00); out.extend(kb); out.extend(dump_vdf(val))
        elif t == 0x01:
            out.append(0x01); out.extend(kb); out.extend(val.encode("utf-8") + b"\x00")
        elif t == 0x02:
            out.append(0x02); out.extend(kb); out.extend(struct.pack("<I", val & 0xFFFFFFFF))
    out.append(0x08)
    return bytes(out)

userdata_dirs = glob.glob(os.path.expanduser("~/.local/share/Steam/userdata/*/config")) + \
                glob.glob(os.path.expanduser("~/.steam/steam/userdata/*/config"))
seen = set()
added = 0

for cfg_dir in userdata_dirs:
    real = os.path.realpath(cfg_dir)
    if real in seen or not os.path.isdir(real):
        continue
    seen.add(real)
    vdf_path = os.path.join(real, "shortcuts.vdf")
    if os.path.exists(vdf_path) and os.path.getsize(vdf_path) > 0:
        root, _ = parse_vdf(open(vdf_path, "rb").read())
    else:
        root = [(0x00, "shortcuts", [])]

    sc_list = None
    for t, k, v in root:
        if t == 0x00 and k.lower() == "shortcuts":
            sc_list = v
            break
    if sc_list is None:
        sc_list = []
        root.append((0x00, "shortcuts", sc_list))

    # Skip if already present
    already = False
    max_idx = -1
    for t, k, v in sc_list:
        if k.isdigit():
            max_idx = max(max_idx, int(k))
        if t == 0x00:
            for ft, fk, fv in v:
                if ft == 0x01 and fk.lower() == "appname" and fv == app_name:
                    already = True
    if already:
        continue

    appid = (zlib.crc32((exe_path + app_name).encode("utf-8")) | 0x80000000) & 0xFFFFFFFF
    new_entry = [
        (0x02, "appid", appid),
        (0x01, "AppName", app_name),
        (0x01, "Exe", f'"{exe_path}"'),
        (0x01, "StartDir", f'"{start_dir}"'),
        (0x01, "icon", ""),
        (0x01, "ShortcutPath", ""),
        (0x01, "LaunchOptions", ""),
        (0x02, "IsHidden", 0),
        (0x02, "AllowDesktopConfig", 1),
        (0x02, "AllowOverlay", 1),
        (0x02, "OpenVR", 1),
        (0x02, "Devkit", 0),
        (0x01, "DevkitGameID", ""),
        (0x02, "DevkitOverrideAppID", 0),
        (0x02, "LastPlayTime", 0),
        (0x01, "FlatpakAppID", ""),
        (0x00, "tags", []),
    ]
    sc_list.append((0x00, str(max_idx + 1), new_entry))
    blob = dump_vdf(root)
    # Round-trip verify before overwriting shortcuts.vdf
    parse_vdf(blob)
    with open(vdf_path, "wb") as f:
        f.write(blob)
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
