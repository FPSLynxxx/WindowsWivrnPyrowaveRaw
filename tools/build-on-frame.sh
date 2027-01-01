#!/usr/bin/env bash
# WiVRn PyroWave VR — One-Command On-Device Builder & Installer for Steam Frame / Linux
#
# Usage:
#   ./build-on-frame.sh                # Install deps, build PyroWave client, install to ~/.local
#   ./build-on-frame.sh --skip-deps    # Skip package manager step (e.g. inside existing container)
#   ./build-on-frame.sh --server       # Also build wivrn-server (for Linux PC host)
#   ./build-on-frame.sh --system       # Install into /usr/local instead of ~/.local

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -f "${SCRIPT_DIR}/CMakeLists.txt" ]]; then
  SRC_DIR="${SCRIPT_DIR}"
elif [[ -f "${SCRIPT_DIR}/../CMakeLists.txt" ]]; then
  SRC_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
else
  echo "ERROR: Could not locate WiVRn CMakeLists.txt next to this script."
  exit 1
fi

SKIP_DEPS=0
BUILD_SERVER="OFF"
INSTALL_ARGS=()

for arg in "$@"; do
  case "$arg" in
    --skip-deps) SKIP_DEPS=1 ;;
    --server) BUILD_SERVER="ON" ;;
    --system) INSTALL_ARGS+=("--system") ;;
    -h|--help)
      sed -n '2,9p' "$0"
      exit 0
      ;;
  esac
done

ARCH="$(uname -m)"
JOBS="$(nproc 2>/dev/null || echo 4)"
echo "============================================================"
echo " WiVRn PyroWave VR — On-Device Steam Frame / Linux Builder"
echo " Source: ${SRC_DIR} | Arch: ${ARCH} | Jobs: ${JOBS}"
echo "============================================================"

install_deps_arch() {
  echo "[1/3] Installing build dependencies via pacman (Arch / SteamOS)..."
  if command -v steamos-readonly >/dev/null 2>&1; then
    if steamos-readonly status 2>/dev/null | grep -qi "enabled"; then
      echo "  Note: SteamOS read-only rootfs detected."
      if command -v distrobox >/dev/null 2>&1; then
        echo "  Launching inside an Ubuntu 24.04 distrobox container (keeps SteamOS rootfs untouched)..."
        distrobox create --yes --name wivrn-build --image ubuntu:24.04 || true
        exec distrobox enter wivrn-build -- bash -lc "cd '${SRC_DIR}' && ./build-on-frame.sh $*"
      else
        echo "  Disabling steamos-readonly temporarily (sudo required)..."
        sudo steamos-readonly disable
        sudo pacman-key --init || true
        sudo pacman-key --populate archlinux holo || true
      fi
    fi
  fi
  sudo pacman -Syu --needed --noconfirm \
    base-devel cmake ninja pkgconf git python \
    vulkan-headers vulkan-icd-loader glslang spirv-tools \
    harfbuzz freetype2 ffmpeg librsvg gettext curl openssl \
    fontconfig pipewire wayland libxrandr libxkbcommon \
    nlohmann-json glm cli11 boost libktx avahi libarchive eigen
}

install_deps_debian() {
  echo "[1/3] Installing build dependencies via apt (Ubuntu / Debian)..."
  sudo apt-get update
  sudo apt-get install -y \
    build-essential cmake ninja-build pkg-config git python3 \
    libvulkan-dev glslang-tools spirv-tools \
    libharfbuzz-dev libfreetype-dev libavcodec-dev libavutil-dev \
    libswscale-dev librsvg2-bin librsvg2-dev gettext libcurl4-openssl-dev \
    libssl-dev libdrm-dev libeigen3-dev libarchive-dev \
    libfontconfig-dev libpipewire-0.3-dev libwayland-dev libxrandr-dev \
    libxkbcommon-dev libpulse-dev libasound2-dev libegl-dev libgl-dev \
    libudev-dev libsystemd-dev libavahi-client-dev \
    nlohmann-json3-dev libglm-dev libcli11-dev libboost-locale-dev libboost-dev

  # Ensure Vulkan 1.4 headers (Ubuntu 24.04 ships 1.3)
  if ! grep -q "VK_API_VERSION_1_4" /usr/include/vulkan/vulkan_core.h 2>/dev/null; then
    echo "  Installing Vulkan 1.4 headers..."
    rm -rf /tmp/vk-headers
    git clone --depth 1 --branch v1.4.309 https://github.com/KhronosGroup/Vulkan-Headers.git /tmp/vk-headers
    cmake -S /tmp/vk-headers -B /tmp/vk-headers/build -DCMAKE_INSTALL_PREFIX=/usr
    sudo cmake --install /tmp/vk-headers/build
  fi

  # Ensure KTX-Software (libktx)
  if ! pkg-config --exists ktx 2>/dev/null && [[ ! -f /usr/include/ktx.h ]]; then
    echo "  Installing KTX-Software 4.4.2 for ${ARCH}..."
    local ktx_arch="arm64"
    [[ "${ARCH}" == "x86_64" ]] && ktx_arch="x86_64"
    curl -fsSL -o /tmp/ktx.deb "https://github.com/KhronosGroup/KTX-Software/releases/download/v4.4.2/KTX-Software-4.4.2-Linux-${ktx_arch}.deb"
    sudo dpkg -i /tmp/ktx.deb || sudo apt-get install -f -y
  fi
}

install_deps_fedora() {
  echo "[1/3] Installing build dependencies via dnf (Fedora)..."
  sudo dnf install -y \
    gcc-c++ cmake ninja-build pkgconf-pkg-config git python3 \
    vulkan-headers vulkan-loader-devel glslang spirv-tools \
    harfbuzz-devel freetype-devel ffmpeg-free-devel librsvg2-devel gettext \
    libcurl-devel openssl-devel fontconfig-devel pipewire-devel \
    wayland-devel libXrandr-devel libxkbcommon-devel json-devel glm-devel \
    CLI11-devel boost-devel avahi-devel libarchive-devel eigen3-devel
}

if [[ "$SKIP_DEPS" -eq 0 ]]; then
  if command -v pacman >/dev/null 2>&1; then
    install_deps_arch "$@"
  elif command -v apt-get >/dev/null 2>&1; then
    install_deps_debian
  elif command -v dnf >/dev/null 2>&1; then
    install_deps_fedora
  else
    echo "WARNING: Unknown package manager — assuming build dependencies are already installed."
  fi
else
  echo "[1/3] Skipping dependency installation (--skip-deps)."
fi

BUILD_DIR="${SRC_DIR}/build-client"
if [[ ! -f "${SRC_DIR}/external/pyrowave-vr/Granite/CMakeLists.txt" ]]; then
  echo "[1.5/3] Checking out Granite (required for PyroWave VR)..."
  (cd "${SRC_DIR}/external/pyrowave-vr" && bash checkout_granite.sh)
fi
echo "[2/3] Configuring & building WiVRn PyroWave Client in ${BUILD_DIR}..."
cmake -S "${SRC_DIR}" -B "${BUILD_DIR}" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DWIVRN_BUILD_SERVER="${BUILD_SERVER}" \
  -DWIVRN_BUILD_CLIENT=ON \
  -DWIVRN_BUILD_DASHBOARD=OFF \
  -DWIVRN_USE_PYROWAVE=ON \
  -DWIVRN_USE_SYSTEM_OPENXR=OFF \
  -DWIVRN_USE_SYSTEM_BOOST=OFF \
  -DWIVRN_COMPRESS_GLB=OFF

cmake --build "${BUILD_DIR}" --parallel "${JOBS}"

echo "[3/3] Installing WiVRn PyroWave binaries & libraries..."
chmod +x "${SRC_DIR}/tools/steamframe-aio.sh"
"${SRC_DIR}/tools/steamframe-aio.sh" install "${INSTALL_ARGS[@]}"

echo ""
echo "============================================================"
echo " DONE! WiVRn PyroWave VR is installed."
echo " Run:   ~/.local/bin/wivrn"
echo " Or launch 'WiVRn PyroWave VR' from your app launcher."
echo " Your Windows PC running SteamVR will auto-appear via mDNS!"
echo "============================================================"
