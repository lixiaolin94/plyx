#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
if [ -f "${ROOT}/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "${ROOT}/.env.local"
  set +a
fi
TURNIP_DIR="${ROOT}/runtime/turnip"
MESA_DIR="${ROOT}/third_party/mesa"
BUILD_DIR="${MESA_DIR}/_build-s2-arm64"
VENV_BIN="${ROOT}/third_party/.venv-mesa/bin"
SYSROOT="${ROOT}/third_party/sysroot-arm64"
CROSS_FILE="${TURNIP_DIR}/aarch64-zig-linux-gnu.local.ini"
NATIVE_FILE="${TURNIP_DIR}/native-host.local.ini"
OUT_BUILD="${ROOT}/build/runtime/turnip/turnip-s2"

# Render machine-local Meson ini files from repo-relative templates (OS-agnostic)
sed "s|@REPO_ROOT@|${ROOT}|g" "${TURNIP_DIR}/aarch64-zig-linux-gnu.ini.in" > "${CROSS_FILE}"
sed "s|@REPO_ROOT@|${ROOT}|g" "${TURNIP_DIR}/native-macos.ini.in" > "${NATIVE_FILE}"

# Ensure toolchain wrappers are executable
chmod +x "${TURNIP_DIR}/toolchain/"*.sh "${TURNIP_DIR}/prepare_sysroot.py"

# Prepare sysroot + native host tools if missing
if [ ! -x "${SYSROOT}/host-bin/wayland-scanner" ] || [ ! -x "${SYSROOT}/host-bin/glslangValidator" ] || [ ! -x "${SYSROOT}/host-bin/bison" ]; then
  python3 "${TURNIP_DIR}/prepare_sysroot.py"
fi

# Put meson venv and native host tools (wayland-scanner, glslangValidator) on PATH (macOS + Linux)
HOST_EXTRA_PATH=""
[ -d "/opt/homebrew/bin" ] && HOST_EXTRA_PATH=":/opt/homebrew/bin"
[ -d "/usr/local/bin" ] && HOST_EXTRA_PATH="${HOST_EXTRA_PATH}:/usr/local/bin"
export PATH="${VENV_BIN}:${SYSROOT}/host-bin${HOST_EXTRA_PATH}:/usr/bin:/bin"
# Native (build machine) pkg-config path for wayland-scanner
export PKG_CONFIG_PATH="${SYSROOT}/host-pkgconfig"
unset PKG_CONFIG_LIBDIR || true
unset PKG_CONFIG_SYSROOT_DIR || true

# Oryon-tuned ARMv8.6-a flags (LSE/LSE2/dotprod/RCPC/FP16/BF16/I8MM + Oryon scheduler;
# explicitly excludes SVE/SVE2/SME/crypto/sha3/sm4/rand/spe for SM8850P ISA safety).
OPT_FLAGS="['-isystem','${SYSROOT}/usr/include/aarch64-linux-gnu','-isystem','${SYSROOT}/usr/include','-O3','-mcpu=oryon_1-aes-sha3-sm4-rand-spe','-fno-plt']"

MESON_ARGS=(
  --cross-file "${CROSS_FILE}"
  --native-file "${NATIVE_FILE}"
  -Dprefix=/usr
  -Dvulkan-drivers=freedreno
  -Dgallium-drivers=
  -Dglx=disabled
  -Degl=disabled
  -Dgles1=disabled
  -Dgles2=disabled
  -Dopengl=false
  -Dgbm=disabled
  -Dglvnd=disabled
  -Dllvm=disabled
  -Dshared-llvm=disabled
  -Dvalgrind=disabled
  -Dlibunwind=disabled
  -Dperfetto=false
  -Dxlib-lease=disabled
  -Dxmlconfig=enabled
  -Dzlib=enabled
  -Dzstd=enabled
  -Dshader-cache=enabled
  -Dfreedreno-kmds=kgsl,msm
  -Dplatforms=x11,wayland
  -Dbuildtype=release
  -Db_ndebug=true
  "-Dc_args=${OPT_FLAGS}"
  "-Dcpp_args=${OPT_FLAGS}"
  -Dstrip=true
  -Dcpp_rtti=false
  -Dsysconfdir=/etc
)

if [ "${1:-}" = "--clean" ] && [ -d "${BUILD_DIR}" ]; then
  rm -rf "${BUILD_DIR}"
fi

if [ ! -f "${BUILD_DIR}/build.ninja" ]; then
  echo "[S2] Configuring Mesa Turnip (aarch64-linux-gnu.2.38, kgsl+msm, x11+wayland)..."
  meson setup "${BUILD_DIR}" "${MESA_DIR}" "${MESON_ARGS[@]}"
else
  echo "[S2] Reconfiguring existing build dir ${BUILD_DIR}..."
  meson configure "${BUILD_DIR}" "${MESON_ARGS[@]:4}"
fi

echo "[S2] Compiling libvulkan_freedreno.so & freedreno_icd..."
ninja -C "${BUILD_DIR}" \
  src/freedreno/vulkan/libvulkan_freedreno.so \
  src/freedreno/vulkan/freedreno_icd.aarch64.json

BUILT_SO="${BUILD_DIR}/src/freedreno/vulkan/libvulkan_freedreno.so"
BUILT_ICD="${BUILD_DIR}/src/freedreno/vulkan/freedreno_icd.aarch64.json"

# Strip explicitly with NDK llvm-strip (meson -Dstrip=true only strips on install)
"${TURNIP_DIR}/toolchain/llvm-strip.sh" --strip-unneeded -o "${BUILD_DIR}/libvulkan_freedreno.stripped.so" "${BUILT_SO}"

mkdir -p "${OUT_BUILD}"

# Rewrite ICD manifest to use relative ./libvulkan_freedreno.so matching turnip-source/turnip_icd.json
python3 - "${BUILT_ICD}" "${OUT_BUILD}/turnip_icd.json" <<'PY'
import json, sys
src, dst = sys.argv[1], sys.argv[2]
data = json.loads(open(src, encoding="utf-8").read())
data["ICD"]["library_path"] = "./libvulkan_freedreno.so"
open(dst, "w", encoding="utf-8").write(json.dumps(data, indent=4) + "\n")
PY

cp -f "${BUILD_DIR}/libvulkan_freedreno.stripped.so" "${OUT_BUILD}/libvulkan_freedreno.so"
cp -f "${TURNIP_DIR}/00-pico-turnip.conf" "${OUT_BUILD}/00-pico-turnip.conf"

echo "[S2] Artifacts written to: ${OUT_BUILD}/"
ls -lh "${OUT_BUILD}/"
