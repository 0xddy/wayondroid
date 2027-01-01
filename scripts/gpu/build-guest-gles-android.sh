#!/bin/bash
# Builds the Android guest GLES/EGL gfxstream encoder libraries against
# the kumquat virtio-gpu ASG transport already built by
# build-mesa-gfxstream-android.sh:
#   - libEGL_emulation.so
#   - libGLESv1_CM_emulation.so
#   - libGLESv2_emulation.so
#
# Usage: scripts/gpu/build-guest-gles-android.sh MESA_DIR GFXSTREAM_DIR OUT_DIR NDK_DIR
set -euo pipefail

if [[ $# != 4 ]]; then
    echo "Usage: $0 MESA_DIR GFXSTREAM_DIR OUT_DIR NDK_DIR" >&2
    exit 1
fi

MESA_DIR="$1"
GFX_DIR="$2"
OUT_DIR="$3"
NDK_DIR="$4"

NDK_BIN="$(echo "$NDK_DIR"/toolchains/llvm/prebuilt/*/bin)"
API=33
TRIPLE=aarch64-linux-android
CXX="$NDK_BIN/${TRIPLE}${API}-clang++"
STRIP="$NDK_BIN/llvm-strip"

BUILD_DIR="$OUT_DIR/build"
SHIM_DIR="$OUT_DIR/include-shims"
GLES_OBJ="$OUT_DIR/gles-obj"
mkdir -p "$GLES_OBJ" "$SHIM_DIR/android-base"

# Extend the android-base/properties.h shim with GetUintProperty (needed by HostConnection.cpp).
cat >"$SHIM_DIR/android-base/properties.h" <<'EOF'
#pragma once
#include <cstdlib>
#include <string>
#include <sys/system_properties.h>
namespace android::base {
inline std::string GetProperty(const std::string& key, const std::string& default_value) {
    char v[PROP_VALUE_MAX] = {};
    return __system_property_get(key.c_str(), v) > 0 ? std::string(v) : default_value;
}
template <typename T>
inline T GetUintProperty(const std::string& key, T default_value) {
    char v[PROP_VALUE_MAX] = {};
    if (__system_property_get(key.c_str(), v) <= 0 || v[0] == '\0') {
        return default_value;
    }
    char* end = nullptr;
    unsigned long long parsed = std::strtoull(v, &end, 0);
    return (end && *end == '\0') ? static_cast<T>(parsed) : default_value;
}
}  // namespace android::base
EOF

cat >"$SHIM_DIR/anw_vndk_decls.h" <<'EOF'
#pragma once
#include <stdint.h>
struct ANativeWindow;
struct ANativeWindowBuffer;
extern "C" {
int ANativeWindow_setUsage(struct ANativeWindow* window, uint64_t usage);
int ANativeWindow_dequeueBuffer(struct ANativeWindow* window, struct ANativeWindowBuffer** buffer, int* fenceFd);
int ANativeWindow_queueBuffer(struct ANativeWindow* window, struct ANativeWindowBuffer* buffer, int fenceFd);
int ANativeWindow_cancelBuffer(struct ANativeWindow* window, struct ANativeWindowBuffer* buffer, int fenceFd);
}
EOF

STUB_DIR="$BUILD_DIR/src/android_stub"
FFI_A="$OUT_DIR/cargo/target/aarch64-linux-android/release/libvirtgpu_kumquat_ffi.a"

COMMON_INCS=(
    "-I$SHIM_DIR"
    "-I$GFX_DIR/third_party/opengl/include"
    "-I$MESA_DIR/include/android_stub"
    "-I$MESA_DIR/include"
    "-I$MESA_DIR/src"
    "-I$MESA_DIR/src/gfxstream/guest/iostream/include"
    "-I$MESA_DIR/src/gfxstream/guest/GoldfishAddressSpace/include"
    "-I$MESA_DIR/src/gfxstream/guest/platform/include"
    "-I$MESA_DIR/src/gfxstream/guest/android/include"
    "-I$MESA_DIR/src/gfxstream/guest/android"
    "-I$MESA_DIR/src/gfxstream/aemu/include"
    "-I$GFX_DIR/common/base/include"
    "-I$GFX_DIR/common/etc/include"
    "-I$GFX_DIR/common/logging/include"
    "-I$GFX_DIR/guest/android-emu"
    "-I$GFX_DIR/guest/gralloc_cb/include"
    "-I$GFX_DIR/guest/OpenglCodecCommon/include"
    "-I$GFX_DIR/guest/OpenglCodecCommon"
    "-I$GFX_DIR/guest/renderControl_enc"
    "-I$GFX_DIR/guest/GLESv1_enc"
    "-I$GFX_DIR/guest/GLESv2_enc"
    "-I$GFX_DIR/guest/OpenglSystemCommon"
    "-I$GFX_DIR/guest/egl"
)

COMMON_FLAGS=(
    -O2
    -fPIC
    -std=c++20
    -fvisibility=default
    -DANDROID=1
    -D__ANDROID__=1
    -DANDROID_API_LEVEL=33
    -DDETECT_OS_ANDROID=1
    -DGFXSTREAM_KUMQUAT_ONLY=1
    -DGL_GLEXT_PROTOTYPES
    -DEGL_EGLEXT_PROTOTYPES
    -DWITH_GLES2
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-unused-function
    -Wno-unused-private-field
    -Wno-sign-compare
    -Wno-shadow
    -Wno-missing-field-initializers
    -Wno-gnu-designator
    -Wno-unused-result
    -Wno-error=nonnull
)

EGL_CORE_SRCS=(
    # common/etc & common/logging
    "$GFX_DIR/common/etc/etc.cpp"
    "$GFX_DIR/common/logging/logging.cpp"
    # guest/android-emu (excluding ring_buffer.c which is in Mesa's libaemu.a)
    "$GFX_DIR/guest/android-emu/aemu/base/AlignedBuf.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/Path.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/Pool.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/Process.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/StringFormat.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/Tracing.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/synchronization/AndroidMessageChannel.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/threads/AndroidFunctorThread.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/threads/AndroidThreadStore.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/threads/AndroidThread_pthread.cpp"
    "$GFX_DIR/guest/android-emu/aemu/base/threads/AndroidWorkPool.cpp"
    # Mesa guest android platform helpers (GrallocGoldfish + ANativeWindowAndroid)
    "$MESA_DIR/src/gfxstream/guest/android/GfxStreamGralloc.cpp"
    "$MESA_DIR/src/gfxstream/guest/android/GrallocGoldfish.cpp"
    "$MESA_DIR/src/gfxstream/guest/android/ANativeWindowAndroid.cpp"
    # OpenglCodecCommon
    "$GFX_DIR/guest/OpenglCodecCommon/ChecksumCalculator.cpp"
    "$GFX_DIR/guest/OpenglCodecCommon/EncoderDebug.cpp"
    "$GFX_DIR/guest/OpenglCodecCommon/GLClientState.cpp"
    "$GFX_DIR/guest/OpenglCodecCommon/GLESTextureUtils.cpp"
    "$GFX_DIR/guest/OpenglCodecCommon/GLSharedGroup.cpp"
    "$GFX_DIR/guest/OpenglCodecCommon/IndexRangeCache.cpp"
    "$GFX_DIR/guest/OpenglCodecCommon/glUtils.cpp"
    # renderControl_enc
    "$GFX_DIR/guest/renderControl_enc/renderControl_client_context.cpp"
    "$GFX_DIR/guest/renderControl_enc/renderControl_enc.cpp"
    "$GFX_DIR/guest/renderControl_enc/renderControl_entry.cpp"
    "$GFX_DIR/guest/renderControl_enc/ExtendedRenderControl.cpp"
    # GLESv1_enc (without gl_entry.cpp; that belongs in libGLESv1_CM_emulation.so)
    "$GFX_DIR/guest/GLESv1_enc/GLEncoder.cpp"
    "$GFX_DIR/guest/GLESv1_enc/GLEncoderUtils.cpp"
    "$GFX_DIR/guest/GLESv1_enc/gl_client_context.cpp"
    "$GFX_DIR/guest/GLESv1_enc/gl_enc.cpp"
    # GLESv2_enc (without gl2_entry.cpp; that belongs in libGLESv2_emulation.so)
    "$GFX_DIR/guest/GLESv2_enc/GL2Encoder.cpp"
    "$GFX_DIR/guest/GLESv2_enc/GL2EncoderUtils.cpp"
    "$GFX_DIR/guest/GLESv2_enc/GLESv2Validation.cpp"
    "$GFX_DIR/guest/GLESv2_enc/IOStream2.cpp"
    "$GFX_DIR/guest/GLESv2_enc/gl2_client_context.cpp"
    "$GFX_DIR/guest/GLESv2_enc/gl2_enc.cpp"
    # OpenglSystemCommon (kumquat ASG only; no QemuPipeStream / VirtioGpuPipeStream)
    "$GFX_DIR/guest/OpenglSystemCommon/FormatConversions.cpp"
    "$GFX_DIR/guest/OpenglSystemCommon/HostConnection.cpp"
    "$GFX_DIR/guest/OpenglSystemCommon/ProcessPipe.cpp"
    "$GFX_DIR/guest/OpenglSystemCommon/ThreadInfo.cpp"
    # EGL
    "$GFX_DIR/guest/egl/ClientAPIExts.cpp"
    "$GFX_DIR/guest/egl/eglDisplay.cpp"
    "$GFX_DIR/guest/egl/egl.cpp"
)

JOBS=6
PIDS=()
EGL_OBJS=()

compile_one() {
    local src="$1"
    local obj="$2"
    local extra=()
    if [[ "$(basename "$src")" == "ANativeWindowAndroid.cpp" ]]; then
        extra+=(-include "$SHIM_DIR/anw_vndk_decls.h")
    fi
    "$CXX" "${COMMON_FLAGS[@]}" "${COMMON_INCS[@]}" ${extra[@]+"${extra[@]}"} -c "$src" -o "$obj"
}

idx=0
for src in "${EGL_CORE_SRCS[@]}"; do
    base="$(basename "$src" .cpp)"
    obj="$GLES_OBJ/${idx}_${base}.o"
    EGL_OBJS+=("$obj")
    idx=$((idx + 1))
    compile_one "$src" "$obj" &
    PIDS+=($!)
    if (( ${#PIDS[@]} >= JOBS )); then
        wait "${PIDS[0]}"
        PIDS=("${PIDS[@]:1}")
    fi
done

GLES1_OBJ="$GLES_OBJ/gles1_gl.o"
GLES2_OBJ="$GLES_OBJ/gles2_gl2.o"
compile_one "$GFX_DIR/guest/GLESv1/gl.cpp" "$GLES1_OBJ" &
PIDS+=($!)
compile_one "$GFX_DIR/guest/GLESv2/gl2.cpp" "$GLES2_OBJ" &
PIDS+=($!)

for pid in "${PIDS[@]}"; do
    wait "$pid"
done

cat >"$GLES_OBJ/vulkan_mapper_stub.cpp" <<'EOF'
#include "GfxStreamVulkanMapper.h"
GfxStreamVulkanMapper::GfxStreamVulkanMapper() {}
GfxStreamVulkanMapper::~GfxStreamVulkanMapper() {}
GfxStreamVulkanMapper* GfxStreamVulkanMapper::getInstance(std::optional<DeviceId>) {
    return nullptr;
}
int32_t GfxStreamVulkanMapper::map(struct VulkanMapperData*) { return -1; }
void GfxStreamVulkanMapper::unmap(struct VulkanMapperData*) {}
EOF

cat >"$GLES_OBJ/nativewindow_stub_ext.cpp" <<'EOF'
#include <stdint.h>
struct ANativeWindow;
extern "C" {
int32_t ANativeWindow_getWidth(struct ANativeWindow*) { return 0; }
int32_t ANativeWindow_getHeight(struct ANativeWindow*) { return 0; }
}
EOF

"$CXX" -O2 -fPIC -shared -Wl,-soname,libnativewindow.so \
    -I"$MESA_DIR/include/android_stub" \
    "$MESA_DIR/src/android_stub/nativewindow_stub.cpp" \
    "$GLES_OBJ/nativewindow_stub_ext.cpp" \
    -o "$GLES_OBJ/libnativewindow.so"

"$CXX" "${COMMON_FLAGS[@]}" "${COMMON_INCS[@]}" \
    "-I$MESA_DIR/src/gfxstream/guest/platform/kumquat/vulkan-mapper" \
    "-I$MESA_DIR/src/vulkan/util" \
    "-I$BUILD_DIR/src/vulkan/util" \
    -c "$GLES_OBJ/vulkan_mapper_stub.cpp" \
    -o "$GLES_OBJ/vulkan_mapper_stub.o"

EGL_OBJS+=("$GLES_OBJ/vulkan_mapper_stub.o")

MESA_ARCHIVES=(
    "$BUILD_DIR/src/gfxstream/guest/GoldfishAddressSpace/libgoldfish_address_space.a"
    "$BUILD_DIR/src/gfxstream/guest/platform/libplatform_virtgpu.a"
    "$BUILD_DIR/src/gfxstream/guest/platform/kumquat/libplatform_virtgpu_kumquat.a"
    "$BUILD_DIR/src/gfxstream/guest/platform/drm/libplatform_virtgpu_drm.a"
    "$BUILD_DIR/src/gfxstream/aemu/libaemu.a"
    "$BUILD_DIR/src/util/libmesa_util.a"
    "$BUILD_DIR/src/util/libmesa_util_simd.a"
    "$FFI_A"
)

STUB_LIBS=(
    "-L$GLES_OBJ"
    "-L$STUB_DIR"
    "-L$BUILD_DIR/subprojects/libdrm-2.4.123"
    -Wl,--as-needed
    -lcutils
    -llog
    -lnativewindow
    -lsync
    -ldrm
    -ldl
    -lm
)

"$CXX" -shared \
    -Wl,-soname,libEGL_emulation.so \
    -static-libstdc++ \
    -Wl,-z,max-page-size=16384 \
    -Wl,--no-undefined \
    "${EGL_OBJS[@]}" \
    -Wl,--start-group "${MESA_ARCHIVES[@]}" -Wl,--end-group \
    "${STUB_LIBS[@]}" \
    -o "$OUT_DIR/libEGL_emulation.so"

"$CXX" -shared \
    -Wl,-soname,libGLESv1_CM_emulation.so \
    -Wl,-rpath,'$ORIGIN' \
    -static-libstdc++ \
    -Wl,-z,max-page-size=16384 \
    -Wl,--no-undefined \
    "$GLES1_OBJ" \
    "$OUT_DIR/libEGL_emulation.so" \
    -Wl,--as-needed -llog -ldl -lm \
    -o "$OUT_DIR/libGLESv1_CM_emulation.so"

"$CXX" -shared \
    -Wl,-soname,libGLESv2_emulation.so \
    -Wl,-rpath,'$ORIGIN' \
    -static-libstdc++ \
    -Wl,-z,max-page-size=16384 \
    -Wl,--no-undefined \
    "$GLES2_OBJ" \
    "$OUT_DIR/libEGL_emulation.so" \
    -Wl,--as-needed -llog -ldl -lm \
    -o "$OUT_DIR/libGLESv2_emulation.so"

"$STRIP" \
    "$OUT_DIR/libEGL_emulation.so" \
    "$OUT_DIR/libGLESv1_CM_emulation.so" \
    "$OUT_DIR/libGLESv2_emulation.so"

ls -lh \
    "$OUT_DIR/libEGL_emulation.so" \
    "$OUT_DIR/libGLESv1_CM_emulation.so" \
    "$OUT_DIR/libGLESv2_emulation.so"
