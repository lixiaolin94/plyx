#!/usr/bin/env bash
# Reproducible build script: Detanup01/gbe_fork (LGPL-3.0) for aarch64-linux-gnu.2.38
# Produces:
#   build/runtime/steam/libsteam_api.so
#   build/runtime/steam/steam_settings/
# And runs the offline ABI contract gate (runtime/steam/verify_abi.py).
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
REPO_ROOT="$(cd -- "$SCRIPT_DIR/../.." && pwd -P)"
GBE_ROOT="$REPO_ROOT/third_party/gbe_fork"
WORK="$REPO_ROOT/build/runtime/steam_work"
OUT_DIR="$REPO_ROOT/build/runtime/steam"
TC="$SCRIPT_DIR/zig_aarch64_glibc238.cmake"

GBE_PINNED_SHA="e7d3b8ea26291f4a30944f2d6e7c2586218c7697"
ABSL_TAG="20250512.1"

mkdir -p "$WORK/src" "$WORK/build" "$WORK/install/aarch64" "$WORK/proto_gen/tf2" "$OUT_DIR"

if [ -f "$REPO_ROOT/.env.local" ]; then
  set -a
  # shellcheck disable=SC1091
  . "$REPO_ROOT/.env.local"
  set +a
fi

# 1. Ensure gbe_fork is cloned at exact pinned commit and patched
if [[ ! -d "$GBE_ROOT" ]]; then
  echo "[S1] Cloning Detanup01/gbe_fork at pinned commit $GBE_PINNED_SHA..."
  mkdir -p "$(dirname "$GBE_ROOT")"
  git clone --no-checkout https://github.com/Detanup01/gbe_fork.git "$GBE_ROOT"
  git -C "$GBE_ROOT" checkout --detach "$GBE_PINNED_SHA"
fi

if ! grep -q "GBE_NO_CURL" "$GBE_ROOT/dll/dll/network.h"; then
  echo "[S1] Applying 01-pico-offline-singleplayer.patch..."
  if [[ -d "$GBE_ROOT/.git" ]]; then
    git -C "$GBE_ROOT" apply "$SCRIPT_DIR/patches/01-pico-offline-singleplayer.patch"
  else
    patch -d "$GBE_ROOT" -p1 < "$SCRIPT_DIR/patches/01-pico-offline-singleplayer.patch"
  fi
fi

if [[ -d "$GBE_ROOT/.git" ]]; then
  ACTUAL_SHA="$(git -C "$GBE_ROOT" rev-parse HEAD 2>/dev/null || echo "unverified")"
  if [[ "$ACTUAL_SHA" != "$GBE_PINNED_SHA" ]]; then
    echo "[S1] WARN: gbe_fork HEAD ($ACTUAL_SHA) differs from pinned ($GBE_PINNED_SHA)" >&2
  fi
else
  ACTUAL_SHA="unverified-no-git"
fi
echo "[S1] gbe_fork commit: $ACTUAL_SHA (expected $GBE_PINNED_SHA)"

# 2. Fetch pinned mbedtls & protobuf tarballs from gbe_fork deps/common branch if absent
DEPS_COMMON="$GBE_ROOT/third-party/deps/common_tmp"
if [[ ! -f "$DEPS_COMMON/mbedtls/mbedtls.tar.gz" || ! -f "$DEPS_COMMON/protobuf/protobuf.tar.gz" ]]; then
  echo "[S1] Sparse-fetching pinned mbedtls & protobuf tarballs..."
  rm -rf "$DEPS_COMMON"
  git clone --depth 1 --branch third-party/deps/common --filter=blob:none --no-checkout \
    https://github.com/Detanup01/gbe_fork.git "$DEPS_COMMON"
  git -C "$DEPS_COMMON" sparse-checkout init --cone
  git -C "$DEPS_COMMON" sparse-checkout set mbedtls protobuf
  git -C "$DEPS_COMMON" checkout
fi

if [[ ! -d "$WORK/src/mbedtls/mbedtls" ]]; then
  mkdir -p "$WORK/src/mbedtls"
  tar -xzf "$DEPS_COMMON/mbedtls/mbedtls.tar.gz" -C "$WORK/src/mbedtls"
fi
if [[ ! -d "$WORK/src/protobuf/protobuf" ]]; then
  mkdir -p "$WORK/src/protobuf"
  tar -xzf "$DEPS_COMMON/protobuf/protobuf.tar.gz" -C "$WORK/src/protobuf"
fi
if [[ ! -d "$WORK/src/protobuf/protobuf/third_party/abseil-cpp" ]]; then
  git clone --depth 1 --branch "$ABSL_TAG" https://github.com/abseil/abseil-cpp.git \
    "$WORK/src/protobuf/protobuf/third_party/abseil-cpp"
fi

# 3. Cross-compile mbedtls for aarch64-linux-gnu.2.38
if [[ ! -f "$WORK/install/aarch64/lib/libmbedcrypto.a" ]]; then
  echo "[S1] Cross-compiling mbedtls..."
  cmake -G Ninja \
    -S "$WORK/src/mbedtls/mbedtls" \
    -B "$WORK/build/mbedtls" \
    -DCMAKE_TOOLCHAIN_FILE="$TC" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$WORK/install/aarch64" \
    -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
    -DENABLE_TESTING=OFF \
    -DENABLE_PROGRAMS=OFF \
    -DMBEDTLS_FATAL_WARNINGS=OFF \
    -DLINK_WITH_PTHREAD=ON
  cmake --build "$WORK/build/mbedtls" -j
  cmake --install "$WORK/build/mbedtls"
fi

# 4. Build native host protoc v34.1
PROTOC="$WORK/build/protobuf-host/protoc"
if [[ ! -x "$PROTOC" ]]; then
  echo "[S1] Building host protoc..."
  cmake -G Ninja \
    -S "$WORK/src/protobuf/protobuf" \
    -B "$WORK/build/protobuf-host" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=17 \
    -Dprotobuf_BUILD_PROTOBUF_BINARIES=ON \
    -Dprotobuf_BUILD_PROTOC_BINARIES=ON \
    -Dprotobuf_BUILD_LIBPROTOC=ON \
    -Dprotobuf_BUILD_LIBUPB=ON \
    -Dprotobuf_BUILD_TESTS=OFF \
    -Dprotobuf_BUILD_EXAMPLES=OFF \
    -Dprotobuf_BUILD_CONFORMANCE=OFF \
    -Dprotobuf_BUILD_SHARED_LIBS=OFF \
    -Dprotobuf_WITH_ZLIB=OFF
  cmake --build "$WORK/build/protobuf-host" --target protoc -j
fi

# 5. Cross-compile libprotobuf + abseil for aarch64-linux-gnu.2.38
if [[ ! -f "$WORK/install/aarch64/lib/libprotobuf.a" ]]; then
  echo "[S1] Cross-compiling libprotobuf + abseil..."
  cmake -G Ninja \
    -S "$WORK/src/protobuf/protobuf" \
    -B "$WORK/build/protobuf-aarch64" \
    -DCMAKE_TOOLCHAIN_FILE="$TC" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_STANDARD=17 \
    -DABSL_PROPAGATE_CXX_STD=ON \
    -DCMAKE_INSTALL_PREFIX="$WORK/install/aarch64" \
    -DCMAKE_IGNORE_PREFIX_PATH="/opt/homebrew;/usr/local" \
    -Dprotobuf_FORCE_FETCH_DEPENDENCIES=ON \
    -DFETCHCONTENT_SOURCE_DIR_ABSL="$WORK/src/protobuf/protobuf/third_party/abseil-cpp" \
    -Dprotobuf_BUILD_PROTOBUF_BINARIES=ON \
    -Dprotobuf_BUILD_PROTOC_BINARIES=OFF \
    -Dprotobuf_BUILD_LIBPROTOC=OFF \
    -Dprotobuf_BUILD_LIBUPB=OFF \
    -Dprotobuf_BUILD_TESTS=OFF \
    -Dprotobuf_BUILD_EXAMPLES=OFF \
    -Dprotobuf_BUILD_CONFORMANCE=OFF \
    -Dprotobuf_DISABLE_RTTI=ON \
    -Dprotobuf_BUILD_SHARED_LIBS=OFF \
    -Dprotobuf_WITH_ZLIB=OFF
  cmake --build "$WORK/build/protobuf-aarch64" -j
  cmake --install "$WORK/build/protobuf-aarch64"
fi

# 6. Generate protobuf C++ sources
PROTO_INC="$WORK/src/protobuf/protobuf/src"
if [[ ! -f "$WORK/proto_gen/net.pb.cc" || ! -f "$WORK/proto_gen/tf2/tf_gcmessages.pb.cc" ]]; then
  echo "[S1] Generating protobuf sources..."
  "$PROTOC" "$GBE_ROOT/dll/gc_steam/steammessages.proto" -I"$GBE_ROOT/dll/gc_steam" -I"$PROTO_INC" --cpp_out="$WORK/proto_gen"
  "$PROTOC" "$GBE_ROOT"/dll/gc_tf2/*.proto -I"$GBE_ROOT/dll/gc_steam" -I"$GBE_ROOT/dll/gc_tf2" -I"$PROTO_INC" --cpp_out="$WORK/proto_gen/tf2"
  "$PROTOC" "$GBE_ROOT/dll/net.proto" -I"$GBE_ROOT/dll" -I"$PROTO_INC" --cpp_out="$WORK/proto_gen"
fi

# 7. Cross-compile gbe_fork libsteam_api.so
echo "[S1] Cross-compiling libsteam_api.so (aarch64-linux-gnu.2.38)..."
cmake -G Ninja \
  -S "$SCRIPT_DIR" \
  -B "$WORK/build/gbe_steam_api" \
  -DCMAKE_TOOLCHAIN_FILE="$TC" \
  -DCMAKE_BUILD_TYPE=Release \
  -DGBE_ROOT="$GBE_ROOT" \
  -DS1_DEPS_PREFIX="$WORK/install/aarch64" \
  -DS1_PROTO_GEN_DIR="$WORK/proto_gen" \
  -DS1_EXPORTS_MAP="$SCRIPT_DIR/exports.map" \
  -DEMU_BUILD_STRING="pico-s1-gbe-${ACTUAL_SHA:0:10}"
cmake --build "$WORK/build/gbe_steam_api" -j

# 8. Stage artifacts into build/runtime/steam/
cp -f "$WORK/build/gbe_steam_api/libsteam_api.so" "$OUT_DIR/libsteam_api.so"
rm -rf "$OUT_DIR/steam_settings"
cp -R "$SCRIPT_DIR/steam_settings" "$OUT_DIR/steam_settings"

# 9. Run Offline ABI Contract Gate
python3 "$SCRIPT_DIR/verify_abi.py" \
  --so "$OUT_DIR/libsteam_api.so" \
  --settings "$OUT_DIR/steam_settings" \
  --report "$OUT_DIR/abi_verification.json"
