// Pure eligibility and ABI helpers for guest HWC single-layer fullscreen
// DEVICE composition passthrough. Shared by hwc_pool.c (guest) and host unit tests.
#pragma once

#include "../display/wayland/wl_sync_protocol.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Standard AOSP HWC 1.x constants (<hardware/hwcomposer_defs.h>, <system/graphics.h>).
enum {
    VINE_HWC_FRAMEBUFFER = 0,
    VINE_HWC_OVERLAY = 1,
    VINE_HWC_BACKGROUND = 2,
    VINE_HWC_FRAMEBUFFER_TARGET = 3,
    VINE_HWC_SIDEBAND = 4,
    VINE_HWC_CURSOR_OVERLAY = 5,
};

enum {
    VINE_HWC_GEOMETRY_CHANGED = 0x00000001u,
    VINE_HWC_SKIP_LAYER = 0x00000001u,
    VINE_HWC_IS_CURSOR_LAYER = 0x00000002u,
};

enum {
    VINE_HWC_BLENDING_NONE = 0x0100,
    VINE_HWC_BLENDING_PREMULT = 0x0105,
    VINE_HWC_BLENDING_COVERAGE = 0x0405,
};

enum {
    VINE_HAL_PIXEL_FORMAT_RGBA_8888 = 1,
    VINE_HAL_PIXEL_FORMAT_RGBX_8888 = 2,
    VINE_HAL_PIXEL_FORMAT_RGB_565 = 4,
    VINE_HAL_PIXEL_FORMAT_BGRA_8888 = 5,
};

#define VINE_CB_MAGIC 0xABFABF05u
#define VINE_CB_NUM_FDS 2
#define VINE_CB_MIN_INTS 17
#define VINE_CB_INT_WIDTH 3
#define VINE_CB_INT_HEIGHT 4
#define VINE_CB_INT_MAGIC 7
#define VINE_CB_INT_HOST_HANDLE 8
#define VINE_CB_INT_FORMAT 9

typedef struct vine_native_handle {
    int version;
    int numFds;
    int numInts;
    int data[1];
} vine_native_handle_t;

typedef struct vine_hwc_rect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} vine_hwc_rect_t;

typedef struct vine_hwc_frect {
    float left;
    float top;
    float right;
    float bottom;
} vine_hwc_frect_t;

typedef struct vine_hwc_region {
    size_t numRects;
    const vine_hwc_rect_t* rects;
} vine_hwc_region_t;

// Exact 64-bit AOSP hwc_layer_1_t layout (120 bytes).
typedef struct vine_hwc_layer_1 {
    int32_t compositionType;
    uint32_t hints;
    uint32_t flags;
    uint32_t pad0;
    const vine_native_handle_t* handle;
    uint32_t transform;
    int32_t blending;
    vine_hwc_frect_t sourceCropf;
    vine_hwc_rect_t displayFrame;
    vine_hwc_region_t visibleRegionScreen;
    int32_t acquireFenceFd;
    int32_t releaseFenceFd;
    uint8_t planeAlpha;
    uint8_t pad1[7];
    vine_hwc_region_t surfaceDamage;
    uint8_t reserved[8];
} vine_hwc_layer_1_t;

typedef struct vine_hwc_display_contents_1 {
    int32_t retireFenceFd;
    uint32_t pad0;
    const vine_native_handle_t* outbuf;
    int32_t outbufAcquireFenceFd;
    uint32_t pad1;
    uint32_t flags;
    uint32_t pad2;
    size_t numHwLayers;
    vine_hwc_layer_1_t hwLayers[1];
} vine_hwc_display_contents_1_t;

#if defined(__LP64__)
#ifdef __cplusplus
static_assert(sizeof(vine_hwc_layer_1_t) == 120, "hwc_layer_1_t ABI size");
static_assert(offsetof(vine_hwc_layer_1_t, handle) == 0x10, "hwc_layer_1_t.handle offset");
static_assert(offsetof(vine_hwc_layer_1_t, transform) == 0x18, "hwc_layer_1_t.transform offset");
static_assert(offsetof(vine_hwc_layer_1_t, sourceCropf) == 0x20, "hwc_layer_1_t.sourceCropf offset");
static_assert(offsetof(vine_hwc_layer_1_t, displayFrame) == 0x30, "hwc_layer_1_t.displayFrame offset");
static_assert(offsetof(vine_hwc_layer_1_t, acquireFenceFd) == 0x50, "hwc_layer_1_t.acquireFenceFd offset");
static_assert(offsetof(vine_hwc_layer_1_t, releaseFenceFd) == 0x54, "hwc_layer_1_t.releaseFenceFd offset");
static_assert(offsetof(vine_hwc_layer_1_t, planeAlpha) == 0x58, "hwc_layer_1_t.planeAlpha offset");
static_assert(offsetof(vine_hwc_display_contents_1_t, flags) == 0x18, "display_contents.flags offset");
static_assert(offsetof(vine_hwc_display_contents_1_t, numHwLayers) == 0x20, "display_contents.numHwLayers offset");
static_assert(offsetof(vine_hwc_display_contents_1_t, hwLayers) == 0x28, "display_contents.hwLayers offset");
#else
_Static_assert(sizeof(vine_hwc_layer_1_t) == 120, "hwc_layer_1_t ABI size");
_Static_assert(offsetof(vine_hwc_layer_1_t, handle) == 0x10, "hwc_layer_1_t.handle offset");
_Static_assert(offsetof(vine_hwc_layer_1_t, transform) == 0x18, "hwc_layer_1_t.transform offset");
_Static_assert(offsetof(vine_hwc_layer_1_t, sourceCropf) == 0x20, "hwc_layer_1_t.sourceCropf offset");
_Static_assert(offsetof(vine_hwc_layer_1_t, displayFrame) == 0x30, "hwc_layer_1_t.displayFrame offset");
_Static_assert(offsetof(vine_hwc_layer_1_t, acquireFenceFd) == 0x50, "hwc_layer_1_t.acquireFenceFd offset");
_Static_assert(offsetof(vine_hwc_layer_1_t, releaseFenceFd) == 0x54, "hwc_layer_1_t.releaseFenceFd offset");
_Static_assert(offsetof(vine_hwc_layer_1_t, planeAlpha) == 0x58, "hwc_layer_1_t.planeAlpha offset");
_Static_assert(offsetof(vine_hwc_display_contents_1_t, flags) == 0x18, "display_contents.flags offset");
_Static_assert(offsetof(vine_hwc_display_contents_1_t, numHwLayers) == 0x20, "display_contents.numHwLayers offset");
_Static_assert(offsetof(vine_hwc_display_contents_1_t, hwLayers) == 0x28, "display_contents.hwLayers offset");
#endif
#endif

typedef struct vine_gpu_handle_info {
    uint32_t host_handle;
    uint32_t width;
    uint32_t height;
    uint32_t format;
} vine_gpu_handle_info_t;

static inline bool vine_hwc_supported_format(uint32_t format) {
    return format == VINE_HAL_PIXEL_FORMAT_RGBA_8888 ||
           format == VINE_HAL_PIXEL_FORMAT_RGBX_8888 ||
           format == VINE_HAL_PIXEL_FORMAT_BGRA_8888 ||
           format == VINE_HAL_PIXEL_FORMAT_RGB_565;
}

static inline bool vine_hwc_extract_gpu_handle(const vine_native_handle_t* h,
                                               vine_gpu_handle_info_t* out) {
    if (!h || h->numFds != VINE_CB_NUM_FDS || h->numInts < VINE_CB_MIN_INTS) return false;
    const int* ints = h->data + h->numFds;
    const uint32_t magic = (uint32_t)ints[VINE_CB_INT_MAGIC];
    const uint32_t host_handle = (uint32_t)ints[VINE_CB_INT_HOST_HANDLE];
    const uint32_t width = (uint32_t)ints[VINE_CB_INT_WIDTH];
    const uint32_t height = (uint32_t)ints[VINE_CB_INT_HEIGHT];
    const uint32_t format = (uint32_t)ints[VINE_CB_INT_FORMAT];
    if (magic != VINE_CB_MAGIC || host_handle == 0) return false;
    if (width == 0 || width > 16384 || height == 0 || height > 16384) return false;
    if (!vine_hwc_supported_format(format)) return false;
    if (out) {
        out->host_handle = host_handle;
        out->width = width;
        out->height = height;
        out->format = format;
    }
    return true;
}

static inline bool vine_hwc_crop_covers_full_buffer(const vine_hwc_frect_t* crop,
                                                    uint32_t buf_w, uint32_t buf_h) {
    if (!crop || buf_w == 0 || buf_h == 0) return false;
    return fabsf(crop->left) <= 0.5f && fabsf(crop->top) <= 0.5f &&
           fabsf(crop->right - (float)buf_w) <= 0.5f &&
           fabsf(crop->bottom - (float)buf_h) <= 0.5f;
}

// True when display contents can be safely promoted to single-layer fullscreen
// DEVICE (HWC_OVERLAY) composition, bypassing guest SurfaceFlinger RenderEngine.
static inline bool vine_hwc_can_passthrough(const vine_hwc_display_contents_1_t* list,
                                            vine_gpu_handle_info_t* out_info) {
    if (!list || list->numHwLayers != 2) return false;
    const vine_hwc_layer_1_t* layer = &list->hwLayers[0];
    const vine_hwc_layer_1_t* target = &list->hwLayers[1];

    if (target->compositionType != VINE_HWC_FRAMEBUFFER_TARGET) return false;
    if (layer->compositionType != VINE_HWC_FRAMEBUFFER &&
        layer->compositionType != VINE_HWC_OVERLAY) {
        return false;
    }
    if (layer->flags & (VINE_HWC_SKIP_LAYER | VINE_HWC_IS_CURSOR_LAYER)) return false;
    if (layer->planeAlpha != 255u) return false;
    if (layer->blending != VINE_HWC_BLENDING_NONE &&
        layer->blending != VINE_HWC_BLENDING_PREMULT) {
        return false;
    }
    if ((layer->transform & ~7u) != 0u) return false;

    const int32_t disp_w = target->displayFrame.right - target->displayFrame.left;
    const int32_t disp_h = target->displayFrame.bottom - target->displayFrame.top;
    if (disp_w <= 0 || disp_h <= 0) return false;
    if (layer->displayFrame.left != target->displayFrame.left ||
        layer->displayFrame.top != target->displayFrame.top ||
        layer->displayFrame.right != target->displayFrame.right ||
        layer->displayFrame.bottom != target->displayFrame.bottom) {
        return false;
    }

    vine_gpu_handle_info_t info;
    if (!vine_hwc_extract_gpu_handle(layer->handle, &info)) return false;
    if (!vine_hwc_crop_covers_full_buffer(&layer->sourceCropf, info.width, info.height)) {
        return false;
    }
    if (out_info) *out_info = info;
    return true;
}

static inline int32_t vine_hwc_clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline int32_t vine_hwc_round_nonneg_i32(float v) {
    return v <= 0.0f ? 0 : (int32_t)(v + 0.5f);
}

// True when all 1..max_layers non-target layers are GPU buffers with valid
// source crops, in-bounds display frames, and API-29 ASurfaceTransaction-
// compatible blending/transforms, allowing host DPU hardware composition
// without guest SurfaceFlinger RenderEngine GPU compositing.
static inline bool vine_hwc_can_multilayer_passthrough(
    const vine_hwc_display_contents_1_t* list,
    vine_sync_layer_desc_t* out_layers,
    size_t max_layers,
    size_t* out_count) {
    if (!list || list->numHwLayers < 2) return false;
    const size_t n = list->numHwLayers - 1;
    if (n == 0 || n > max_layers || n > VINE_SYNC_MAX_LAYERS) return false;
    const vine_hwc_layer_1_t* target = &list->hwLayers[n];
    if (target->compositionType != VINE_HWC_FRAMEBUFFER_TARGET) return false;

    const int32_t disp_l = target->displayFrame.left;
    const int32_t disp_t = target->displayFrame.top;
    const int32_t disp_r = target->displayFrame.right;
    const int32_t disp_b = target->displayFrame.bottom;
    if (disp_r <= disp_l || disp_b <= disp_t) return false;

    for (size_t i = 0; i < n; ++i) {
        const vine_hwc_layer_1_t* layer = &list->hwLayers[i];
        if (layer->compositionType != VINE_HWC_FRAMEBUFFER &&
            layer->compositionType != VINE_HWC_OVERLAY) {
            return false;
        }
        if (layer->flags & (VINE_HWC_SKIP_LAYER | VINE_HWC_IS_CURSOR_LAYER)) return false;
        if (layer->blending != VINE_HWC_BLENDING_NONE &&
            layer->blending != VINE_HWC_BLENDING_PREMULT) {
            return false;
        }
        if ((layer->transform & ~7u) != 0u) return false;

        vine_gpu_handle_info_t info;
        if (!vine_hwc_extract_gpu_handle(layer->handle, &info)) return false;
        if ((info.host_handle & ~VINE_SYNC_RESOURCE_MASK) != 0u) return false;

        // Validate sourceCropf within buffer bounds and non-empty.
        if (layer->sourceCropf.left < -0.5f || layer->sourceCropf.top < -0.5f ||
            layer->sourceCropf.right > (float)info.width + 0.5f ||
            layer->sourceCropf.bottom > (float)info.height + 0.5f ||
            layer->sourceCropf.right <= layer->sourceCropf.left + 0.5f ||
            layer->sourceCropf.bottom <= layer->sourceCropf.top + 0.5f) {
            return false;
        }
        const int32_t sl = vine_hwc_clamp_i32(vine_hwc_round_nonneg_i32(layer->sourceCropf.left), 0, (int32_t)info.width);
        const int32_t st = vine_hwc_clamp_i32(vine_hwc_round_nonneg_i32(layer->sourceCropf.top), 0, (int32_t)info.height);
        const int32_t sr = vine_hwc_clamp_i32(vine_hwc_round_nonneg_i32(layer->sourceCropf.right), 0, (int32_t)info.width);
        const int32_t sb = vine_hwc_clamp_i32(vine_hwc_round_nonneg_i32(layer->sourceCropf.bottom), 0, (int32_t)info.height);
        if (sr <= sl || sb <= st) return false;

        // Require displayFrame within target bounds so ASurfaceTransaction_setGeometry
        // stays identical across Android 10-16 without needing API 31+ setCrop.
        if (layer->displayFrame.left < disp_l || layer->displayFrame.top < disp_t ||
            layer->displayFrame.right > disp_r || layer->displayFrame.bottom > disp_b ||
            layer->displayFrame.right <= layer->displayFrame.left ||
            layer->displayFrame.bottom <= layer->displayFrame.top) {
            return false;
        }

        if (out_layers) {
            vine_sync_layer_desc_t* d = &out_layers[i];
            memset(d, 0, sizeof(*d));
            d->resource = info.host_handle;
            d->buf_width = info.width;
            d->buf_height = info.height;
            d->format = info.format;
            d->src_left = sl;
            d->src_top = st;
            d->src_right = sr;
            d->src_bottom = sb;
            d->dst_left = layer->displayFrame.left - disp_l;
            d->dst_top = layer->displayFrame.top - disp_t;
            d->dst_right = layer->displayFrame.right - disp_l;
            d->dst_bottom = layer->displayFrame.bottom - disp_t;
            d->transform = layer->transform & 7u;
            d->alpha = (uint32_t)layer->planeAlpha;
            d->flags = (layer->blending == VINE_HWC_BLENDING_PREMULT || layer->planeAlpha < 255u)
                           ? VINE_LAYER_F_PREMULT
                           : 0u;
        }
    }
    if (out_count) *out_count = n;
    return true;
}

// Stable, unique native_handle_t* key table keyed by monotonic Kumquat
// host_handle (ColorBuffer id). hwcomposer.waydroid.so in single-window mode
// (use_subsurface == false) keeps buffer_map keyed only by the native_handle_t*
// pointer address and skips buffer_map.clear() even on HWC_GEOMETRY_CHANGED.
// Giving every newly observed host_handle a never-reused key pointer from a
// monotonic arena guarantees hwcomposer.waydroid.so never hits a stale
// wl_buffer when an app is force-stopped and relaunched and scudo recycles the
// same native_handle_t* heap addresses.
#define VINE_DEVICE_KEY_CACHE_CAP 32
#define VINE_HANDLE_KEY_SLOT_BYTES 128
#define VINE_HANDLE_KEY_MAX_DATA_INTS 28

typedef struct vine_device_key_entry {
    uint32_t host_handle;
    uint64_t last_use;
    void* key_slot;
} vine_device_key_entry_t;

typedef struct vine_device_key_cache {
    vine_device_key_entry_t entries[VINE_DEVICE_KEY_CACHE_CAP];
    size_t count;
    uint64_t clock;
} vine_device_key_cache_t;

static inline void* vine_device_key_find(vine_device_key_cache_t* cache, uint32_t host_handle) {
    if (!cache || host_handle == 0) return NULL;
    for (size_t i = 0; i < cache->count; ++i) {
        if (cache->entries[i].host_handle == host_handle) {
            cache->entries[i].last_use = ++cache->clock;
            return cache->entries[i].key_slot;
        }
    }
    return NULL;
}

static inline void vine_device_key_insert(vine_device_key_cache_t* cache,
                                          uint32_t host_handle,
                                          void* key_slot) {
    if (!cache || host_handle == 0 || !key_slot) return;
    for (size_t i = 0; i < cache->count; ++i) {
        if (cache->entries[i].host_handle == host_handle) {
            cache->entries[i].key_slot = key_slot;
            cache->entries[i].last_use = ++cache->clock;
            return;
        }
    }
    size_t slot = cache->count;
    if (slot >= VINE_DEVICE_KEY_CACHE_CAP) {
        slot = 0;
        for (size_t i = 1; i < cache->count; ++i) {
            if (cache->entries[i].last_use < cache->entries[slot].last_use) slot = i;
        }
    } else {
        ++cache->count;
    }
    cache->entries[slot].host_handle = host_handle;
    cache->entries[slot].key_slot = key_slot;
    cache->entries[slot].last_use = ++cache->clock;
}

static inline bool vine_copy_native_handle_to_slot(void* dst_slot,
                                                   size_t dst_bytes,
                                                   const vine_native_handle_t* src) {
    if (!dst_slot || !src || src->numFds < 0 || src->numInts < 0) return false;
    const size_t data_count = (size_t)src->numFds + (size_t)src->numInts;
    if (data_count == 0 || data_count > VINE_HANDLE_KEY_MAX_DATA_INTS) return false;
    const size_t total = offsetof(vine_native_handle_t, data) + data_count * sizeof(int);
    if (total > dst_bytes) return false;
    memset(dst_slot, 0, dst_bytes);
    memcpy(dst_slot, src, total);
    return true;
}

#ifdef __cplusplus
}
#endif
