// Loaded by vendor.hwcomposer-2-1 only.
// 1. Guards HIDL RPC threadpool sizing (libhidlbase aborts on shrink).
// 2. Translates ro.hardware.gralloc=default -> vine when Vine GPU is active,
//    and deduplicates redundant per-frame waydroid.open_windows/active_apps writes.
// 3. Enables single-layer fullscreen DEVICE (HWC_OVERLAY) passthrough over
//    Waydroid's HWC 1.x device with monotonic host_handle key slots and
//    end-to-end acquire/release fence forwarding over wayland-0.sync.
#include "hwc_gralloc.h"
#include "hwc_key_arena.h"
#include "hwc_passthrough.h"
#include "hwc_sync_client.h"
#include "../display/wayland/wl_sync_protocol.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/system_properties.h>
#include <unistd.h>

typedef void (*configure_fn)(size_t, bool);
#define CONFIGURE "_ZN7android8hardware22configureRpcThreadpoolEmb"
void configure_pool(size_t count, bool join) __asm__(CONFIGURE);
void configure_pool(size_t count, bool join) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static size_t configured;
    pthread_mutex_lock(&lock);
    if (count > configured) {
        configure_fn configure = (configure_fn)dlsym(RTLD_NEXT, CONFIGURE);
        if (!configure) abort();
        configure(count, join);
        configured = count;
    }
    pthread_mutex_unlock(&lock);
}

typedef int (*set_fn)(const char*, const char*);
static pthread_once_t lookup_once = PTHREAD_ONCE_INIT;
static vine_prop_get_fn get_property;
static set_fn set_property;

static int read_original(const char* key, char* value, const char* fallback) {
    int len = __system_property_get(key, value);
    if (!len && fallback) {
        strlcpy(value, fallback, PROP_VALUE_MAX);
        len = (int)strlen(value);
    }
    return len;
}

static void lookup_get(void) {
    get_property = (vine_prop_get_fn)dlsym(RTLD_NEXT, "property_get");
    if (!get_property) get_property = read_original;
    set_property = (set_fn)dlsym(RTLD_NEXT, "property_set");
}

int property_get(const char* key, char* value, const char* fallback) {
    pthread_once(&lookup_once, lookup_get);
    const int len = get_property(key, value, fallback);
    return vine_hwc_gralloc(key, value, len, get_property);
}

int property_set(const char* key, const char* value) {
    pthread_once(&lookup_once, lookup_get);
    // Waydroid's full_ui_mode_base::cleanup_stale_windows() calls
    // property_set("waydroid.open_windows", ...) on every hwc_set() frame,
    // which otherwise opens a property_service socket and wakes init 60x/s
    // to write the exact same value. Skip redundant no-op writes while still
    // forwarding every real transition or first-time set.
    if (key && value &&
        (strcmp(key, "waydroid.open_windows") == 0 ||
         strcmp(key, "waydroid.active_apps") == 0)) {
        if (__system_property_find(key) != NULL) {
            char cur[PROP_VALUE_MAX];
            if (get_property(key, cur, "") >= 0 && strcmp(cur, value) == 0) {
                return 0;
            }
        }
    }
    return set_property ? set_property(key, value) : __system_property_set(key, value);
}

static bool vine_gpu_active(void) {
    pthread_once(&lookup_once, lookup_get);
    char prop[PROP_VALUE_MAX];
    if (get_property("ro.vendor.vine.gpu", prop, "") != 1 || strcmp(prop, "1") != 0) return false;
    if (get_property("ro.hardware.vulkan", prop, "") != 9 || strcmp(prop, "gfxstream") != 0) {
        return false;
    }
    return true;
}

// ---- Minimal AOSP <hardware/hardware.h> & <hardware/hwcomposer.h> ABI ----
struct vine_hw_module_t;
struct vine_hw_device_t;

typedef struct vine_hw_module_methods_t {
    int (*open)(const struct vine_hw_module_t* module, const char* id,
                struct vine_hw_device_t** device);
} vine_hw_module_methods_t;

typedef struct vine_hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char* id;
    const char* name;
    const char* author;
    vine_hw_module_methods_t* methods;
    void* dso;
    uint64_t reserved[32 - 7];
} vine_hw_module_t;

typedef struct vine_hw_device_t {
    uint32_t tag;
    uint32_t version;
    vine_hw_module_t* module;
    uint64_t reserved[12];
    int (*close)(struct vine_hw_device_t* device);
} vine_hw_device_t;

typedef struct vine_hwc_composer_device_1 {
    vine_hw_device_t common;
    int (*prepare)(struct vine_hwc_composer_device_1* dev, size_t numDisplays,
                   vine_hwc_display_contents_1_t** displays);
    int (*set)(struct vine_hwc_composer_device_1* dev, size_t numDisplays,
               vine_hwc_display_contents_1_t** displays);
} vine_hwc_composer_device_1_t;

#if defined(__LP64__)
_Static_assert(sizeof(vine_hw_device_t) == 0x78, "hw_device_t ABI size");
_Static_assert(offsetof(vine_hwc_composer_device_1_t, prepare) == 0x78, "hwc.prepare offset");
_Static_assert(offsetof(vine_hwc_composer_device_1_t, set) == 0x80, "hwc.set offset");
#endif

// ---- HWC1 prepare/set wrapper state ----
static pthread_mutex_t g_hwc_lock = PTHREAD_MUTEX_INITIALIZER;
static const vine_hw_module_t* g_real_module = NULL;
static vine_hw_module_t g_wrapped_module;
static vine_hw_module_methods_t g_wrapped_methods;
static vine_hwc_composer_device_1_t* g_device = NULL;
static int (*g_real_prepare)(vine_hwc_composer_device_1_t*, size_t,
                             vine_hwc_display_contents_1_t**) = NULL;
static int (*g_real_set)(vine_hwc_composer_device_1_t*, size_t,
                         vine_hwc_display_contents_1_t**) = NULL;
static int (*g_real_close)(vine_hw_device_t*) = NULL;

static int vine_hwc_prepare(vine_hwc_composer_device_1_t* dev, size_t numDisplays,
                            vine_hwc_display_contents_1_t** displays) {
    int (*real_prepare)(vine_hwc_composer_device_1_t*, size_t, vine_hwc_display_contents_1_t**);
    pthread_mutex_lock(&g_hwc_lock);
    real_prepare = g_real_prepare;
    pthread_mutex_unlock(&g_hwc_lock);
    if (!real_prepare) return -EINVAL;

    const int rc = real_prepare(dev, numDisplays, displays);
    if (rc != 0 || numDisplays < 1 || !displays || !displays[0]) return rc;

    vine_hwc_display_contents_1_t* d0 = displays[0];
    if (vine_hwc_can_passthrough(d0, NULL)) {
        d0->hwLayers[0].compositionType = VINE_HWC_OVERLAY;
    } else {
        pthread_once(&lookup_once, lookup_get);
        size_t ml_count = 0;
        if (vine_hwc_sync_ready(get_property) &&
            vine_hwc_can_multilayer_passthrough(d0, NULL, VINE_SYNC_MAX_LAYERS, &ml_count)) {
            for (size_t i = 0; i < ml_count; ++i) {
                d0->hwLayers[i].compositionType = VINE_HWC_OVERLAY;
            }
        }
    }
    return rc;
}

static int vine_hwc_set(vine_hwc_composer_device_1_t* dev, size_t numDisplays,
                        vine_hwc_display_contents_1_t** displays) {
    int (*real_set)(vine_hwc_composer_device_1_t*, size_t, vine_hwc_display_contents_1_t**);
    pthread_mutex_lock(&g_hwc_lock);
    real_set = g_real_set;
    pthread_mutex_unlock(&g_hwc_lock);
    if (!real_set) return -EINVAL;

    pthread_once(&lookup_once, lookup_get);
    vine_hwc_display_contents_1_t* d0 = (numDisplays >= 1 && displays) ? displays[0] : NULL;
    vine_gpu_handle_info_t gpu_info;
    const bool is_device_passthrough =
        d0 && d0->numHwLayers == 2 &&
        d0->hwLayers[0].compositionType == VINE_HWC_OVERLAY &&
        d0->hwLayers[1].compositionType == VINE_HWC_FRAMEBUFFER_TARGET &&
        vine_hwc_can_passthrough(d0, &gpu_info);

    // Check multi-layer (1..8 GPU layers with crops/alpha/overlays) DEVICE passthrough.
    vine_sync_layer_desc_t ml_layers[VINE_SYNC_MAX_LAYERS];
    size_t ml_count = 0;
    bool is_multilayer_passthrough = false;
    if (!is_device_passthrough && d0 && d0->numHwLayers >= 2 &&
        d0->numHwLayers <= VINE_SYNC_MAX_LAYERS + 1 &&
        d0->hwLayers[d0->numHwLayers - 1].compositionType == VINE_HWC_FRAMEBUFFER_TARGET) {
        bool all_overlay = true;
        for (size_t i = 0; i + 1 < d0->numHwLayers; ++i) {
            if (d0->hwLayers[i].compositionType != VINE_HWC_OVERLAY) {
                all_overlay = false;
                break;
            }
        }
        if (all_overlay &&
            vine_hwc_can_multilayer_passthrough(d0, ml_layers, VINE_SYNC_MAX_LAYERS, &ml_count)) {
            is_multilayer_passthrough = true;
        }
    }

    if (is_multilayer_passthrough) {
        int release_evs[VINE_SYNC_MAX_LAYERS];
        int acquire_fds[VINE_SYNC_MAX_LAYERS];
        int send_fds[VINE_SYNC_MAX_LAYERS * 2];
        size_t n_send_fds = 0;
        bool alloc_ok = true;

        for (size_t i = 0; i < ml_count; ++i) {
            release_evs[i] = -1;
            acquire_fds[i] = d0->hwLayers[i].acquireFenceFd;
            d0->hwLayers[i].acquireFenceFd = -1;
            release_evs[i] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
            if (release_evs[i] < 0) {
                alloc_ok = false;
            } else {
                send_fds[n_send_fds++] = release_evs[i];
                if (acquire_fds[i] >= 0) {
                    ml_layers[i].flags |= VINE_LAYER_F_HAS_ACQUIRE;
                    send_fds[n_send_fds++] = acquire_fds[i];
                }
            }
        }

        bool forwarded = false;
        if (alloc_ok) {
            forwarded = vine_hwc_sync_send_multilayer(
                ml_layers, ml_count, send_fds, n_send_fds, get_property);
        }
        if (forwarded) {
            for (size_t i = 0; i < ml_count; ++i) {
                if (acquire_fds[i] >= 0) close(acquire_fds[i]);
            }
        } else {
            for (size_t i = 0; i < ml_count; ++i) {
                if (release_evs[i] >= 0) {
                    close(release_evs[i]);
                    release_evs[i] = -1;
                }
                vine_hwc_wait_and_close_acquire_fence(acquire_fds[i], 500);
            }
        }

        // Present layer 0 through HWC_FRAMEBUFFER_TARGET so hwcomposer.waydroid.so
        // drives its Wayland commit + wp_presentation pacing while vine_wl pairs
        // the commit with the multi-layer packet just sent over wayland-0.sync.
        void* new_key_slot = NULL;
        const vine_native_handle_t* key_handle =
            vine_hwc_key_arena_resolve(d0->hwLayers[0].handle, ml_layers[0].resource, &new_key_slot);

        vine_hwc_layer_1_t saved_layers[VINE_SYNC_MAX_LAYERS];
        for (size_t i = 0; i < ml_count; ++i) saved_layers[i] = d0->hwLayers[i];
        const vine_hwc_layer_1_t saved_target = d0->hwLayers[ml_count];
        if (saved_target.acquireFenceFd >= 0) close(saved_target.acquireFenceFd);

        d0->hwLayers[ml_count].handle = key_handle;
        d0->hwLayers[ml_count].transform = saved_layers[0].transform;
        d0->hwLayers[ml_count].blending = saved_layers[0].blending;
        d0->hwLayers[ml_count].acquireFenceFd = -1;
        d0->hwLayers[ml_count].releaseFenceFd = -1;
        d0->hwLayers[ml_count].planeAlpha = 255u;

        const int rc = real_set(dev, numDisplays, displays);
        if (rc == 0) vine_hwc_key_arena_commit(ml_layers[0].resource, new_key_slot);

        for (size_t i = 0; i <= ml_count; ++i) {
            if (d0->hwLayers[i].releaseFenceFd >= 0) close(d0->hwLayers[i].releaseFenceFd);
        }
        for (size_t i = 0; i < ml_count; ++i) {
            d0->hwLayers[i] = saved_layers[i];
            d0->hwLayers[i].acquireFenceFd = -1;
            if (rc == 0 && forwarded && release_evs[i] >= 0) {
                d0->hwLayers[i].releaseFenceFd = release_evs[i];
            } else {
                if (release_evs[i] >= 0) close(release_evs[i]);
                d0->hwLayers[i].releaseFenceFd = -1;
            }
        }
        d0->hwLayers[ml_count] = saved_target;
        d0->hwLayers[ml_count].acquireFenceFd = -1;
        d0->hwLayers[ml_count].releaseFenceFd = -1;
        return rc;
    }

    if (!is_device_passthrough) {
        // Also key CLIENT framebuffer target handles by monotonic host_handle so
        // FramebufferSurface reallocations can never hit stale buffer_map entries,
        // and forward its acquire sync_file to vine_wl -> DisplayBridge -> host SF
        // so hwcomposer.waydroid.so skips blocking sync_wait().
        if (d0 && d0->numHwLayers >= 1) {
            vine_hwc_layer_1_t* target = &d0->hwLayers[d0->numHwLayers - 1];
            vine_gpu_handle_info_t fb_info;
            if (target->compositionType == VINE_HWC_FRAMEBUFFER_TARGET &&
                vine_hwc_extract_gpu_handle(target->handle, &fb_info)) {
                if (target->acquireFenceFd >= 0 &&
                    (fb_info.host_handle & ~VINE_SYNC_RESOURCE_MASK) == 0 &&
                    vine_hwc_sync_send_fences(fb_info.host_handle | VINE_SYNC_ACQUIRE_ONLY_BIT,
                                              &target->acquireFenceFd, 1, get_property)) {
                    close(target->acquireFenceFd);
                    target->acquireFenceFd = -1;
                }
                const vine_native_handle_t* saved_handle = target->handle;
                void* new_slot = NULL;
                target->handle = vine_hwc_key_arena_resolve(saved_handle, fb_info.host_handle, &new_slot);
                const int rc = real_set(dev, numDisplays, displays);
                target->handle = saved_handle;
                if (rc == 0) vine_hwc_key_arena_commit(fb_info.host_handle, new_slot);
                return rc;
            }
        }
        return real_set(dev, numDisplays, displays);
    }

    // Single-layer fullscreen DEVICE passthrough path:
    // 1. Pre-register the non-consumable eventfd release fence AND forward the
    //    game's GPU acquire sync_file fd to vine_wl -> DisplayBridge -> host
    //    SurfaceFlinger in one SCM_RIGHTS sendmsg.
    const int acquire_fd = d0->hwLayers[0].acquireFenceFd;
    d0->hwLayers[0].acquireFenceFd = -1;
    int release_ev = -1;
    if ((gpu_info.host_handle & ~VINE_SYNC_RESOURCE_MASK) == 0) {
        release_ev = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    }
    bool fences_forwarded = false;
    if (release_ev >= 0) {
        int send_fds[2] = {release_ev, acquire_fd};
        const size_t n_fds = (acquire_fd >= 0) ? 2u : 1u;
        fences_forwarded = vine_hwc_sync_send_fences(
            gpu_info.host_handle | VINE_SYNC_PRECOMMIT_BIT, send_fds, n_fds, get_property);
        if (!fences_forwarded) {
            close(release_ev);
            release_ev = -1;
        }
    }
    if (fences_forwarded) {
        if (acquire_fd >= 0) close(acquire_fd);
    } else {
        // Fallback when wayland-0.sync is unavailable: wait safely before present.
        vine_hwc_wait_and_close_acquire_fence(acquire_fd, 500);
    }

    // 2. Map this Kumquat host_handle to a stable, never-reused native_handle_t* slot.
    void* new_key_slot = NULL;
    const vine_native_handle_t* key_handle =
        vine_hwc_key_arena_resolve(d0->hwLayers[0].handle, gpu_info.host_handle, &new_key_slot);

    // 3. Temporarily present layer 0 through HWC_FRAMEBUFFER_TARGET so
    //    hwcomposer.waydroid.so reuses its existing Wayland/android_wlegl/
    //    wp_presentation path untouched.
    const vine_hwc_layer_1_t saved_layer0 = d0->hwLayers[0];
    const vine_hwc_layer_1_t saved_target = d0->hwLayers[1];
    if (saved_target.acquireFenceFd >= 0) close(saved_target.acquireFenceFd);

    d0->hwLayers[1].handle = key_handle;
    d0->hwLayers[1].transform = saved_layer0.transform;
    d0->hwLayers[1].blending = saved_layer0.blending;
    d0->hwLayers[1].sourceCropf = saved_layer0.sourceCropf;
    d0->hwLayers[1].displayFrame = saved_layer0.displayFrame;
    d0->hwLayers[1].visibleRegionScreen = saved_layer0.visibleRegionScreen;
    d0->hwLayers[1].acquireFenceFd = -1;
    d0->hwLayers[1].releaseFenceFd = -1;
    d0->hwLayers[1].planeAlpha = saved_layer0.planeAlpha;

    const int rc = real_set(dev, numDisplays, displays);

    if (rc == 0) vine_hwc_key_arena_commit(gpu_info.host_handle, new_key_slot);

    const int target_release_fd = d0->hwLayers[1].releaseFenceFd;
    if (target_release_fd >= 0) close(target_release_fd);
    d0->hwLayers[0] = saved_layer0;
    d0->hwLayers[1] = saved_target;
    d0->hwLayers[0].acquireFenceFd = -1;
    if (rc == 0 && release_ev >= 0) {
        d0->hwLayers[0].releaseFenceFd = release_ev;
    } else {
        if (release_ev >= 0) close(release_ev);
        d0->hwLayers[0].releaseFenceFd = -1;
    }
    d0->hwLayers[1].acquireFenceFd = -1;
    d0->hwLayers[1].releaseFenceFd = -1;

    return rc;
}

static int vine_hwc_close(vine_hw_device_t* device) {
    int (*real_close)(vine_hw_device_t*) = NULL;
    pthread_mutex_lock(&g_hwc_lock);
    if ((vine_hwc_composer_device_1_t*)device == g_device) {
        real_close = g_real_close;
        g_device = NULL;
        g_real_prepare = NULL;
        g_real_set = NULL;
        g_real_close = NULL;
        vine_hwc_key_arena_reset();
        vine_hwc_sync_disconnect();
    }
    pthread_mutex_unlock(&g_hwc_lock);
    return real_close ? real_close(device) : 0;
}

static int wrapped_hwc_open(const vine_hw_module_t* module, const char* id,
                            vine_hw_device_t** device) {
    (void)module;
    pthread_mutex_lock(&g_hwc_lock);
    const vine_hw_module_t* real_mod = g_real_module;
    pthread_mutex_unlock(&g_hwc_lock);
    if (!real_mod || !real_mod->methods || !real_mod->methods->open) return -EINVAL;

    const int rc = real_mod->methods->open(real_mod, id, device);
    if (rc != 0 || !id || strcmp(id, "composer") != 0 || !device || !*device) return rc;

    vine_hwc_composer_device_1_t* hwc = (vine_hwc_composer_device_1_t*)(*device);
    if (hwc->prepare && hwc->set && vine_gpu_active()) {
        pthread_mutex_lock(&g_hwc_lock);
        g_device = hwc;
        g_real_prepare = hwc->prepare;
        g_real_set = hwc->set;
        g_real_close = hwc->common.close;
        vine_hwc_key_arena_reset();
        hwc->prepare = vine_hwc_prepare;
        hwc->set = vine_hwc_set;
        hwc->common.close = vine_hwc_close;
        pthread_mutex_unlock(&g_hwc_lock);
    }
    return rc;
}

typedef int (*hw_get_module_fn)(const char*, const vine_hw_module_t**);

int hw_get_module(const char* id, const vine_hw_module_t** module) {
    static hw_get_module_fn real_get_module = NULL;
    if (!real_get_module) {
        real_get_module = (hw_get_module_fn)dlsym(RTLD_NEXT, "hw_get_module");
    }
    if (!real_get_module) return -ENOENT;
    const int rc = real_get_module(id, module);
    if (rc != 0 || !id || strcmp(id, "hwcomposer") != 0 || !module || !*module) return rc;
    if (!(*module)->methods || !(*module)->methods->open || !vine_gpu_active()) return rc;

    pthread_mutex_lock(&g_hwc_lock);
    g_real_module = *module;
    g_wrapped_module = **module;
    g_wrapped_methods = *((*module)->methods);
    g_wrapped_methods.open = wrapped_hwc_open;
    g_wrapped_module.methods = &g_wrapped_methods;
    *module = &g_wrapped_module;
    pthread_mutex_unlock(&g_hwc_lock);
    return rc;
}
