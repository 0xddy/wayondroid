// Loaded by vendor.hwcomposer-2-1 only.
// 1. Guards HIDL RPC threadpool sizing (libhidlbase aborts on shrink).
// 2. Translates ro.hardware.gralloc=default -> vine when Vine GPU is active.
// 3. Enables single-layer fullscreen DEVICE (HWC_OVERLAY) passthrough over
//    Waydroid's HWC 1.x device, with acquire-fence wait, buffer-cache
//    invalidation on handle address reuse, and an event-driven release barrier
//    against vine_wl so a game never overwrites a buffer still scanning out.
#include "hwc_gralloc.h"
#include "hwc_passthrough.h"

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <time.h>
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

typedef int (*get_fn)(const char*, char*, const char*);
static pthread_once_t lookup_once = PTHREAD_ONCE_INIT;
static get_fn get_property;

static int read_original(const char* key, char* value, const char* fallback) {
    int len = __system_property_get(key, value);
    if (!len && fallback) {
        strlcpy(value, fallback, PROP_VALUE_MAX);
        len = (int)strlen(value);
    }
    return len;
}

static void lookup_get(void) {
    get_property = (get_fn)dlsym(RTLD_NEXT, "property_get");
    if (!get_property) get_property = read_original;
}

int property_get(const char* key, char* value, const char* fallback) {
    pthread_once(&lookup_once, lookup_get);
    const int len = get_property(key, value, fallback);
    return vine_hwc_gralloc(key, value, len, get_property);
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

// ---- Event-driven release barrier against vine_wl's wayland-0.sync ----
static int g_sync_fd = -1;

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sync_disconnect(void) {
    if (g_sync_fd >= 0) {
        close(g_sync_fd);
        g_sync_fd = -1;
    }
}

static int sync_connect(void) {
    if (g_sync_fd >= 0) return g_sync_fd;
    pthread_once(&lookup_once, lookup_get);
    char dir[PROP_VALUE_MAX];
    char disp[PROP_VALUE_MAX];
    if (get_property("waydroid.xdg_runtime_dir", dir, "") <= 0) {
        const char* env = getenv("XDG_RUNTIME_DIR");
        strlcpy(dir, (env && env[0]) ? env : "/run/user/1000", sizeof(dir));
    }
    if (get_property("waydroid.wayland_display", disp, "") <= 0) {
        const char* env = getenv("WAYLAND_DISPLAY");
        strlcpy(disp, (env && env[0]) ? env : "wayland-0", sizeof(disp));
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    const int n = snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s.sync", dir, disp);
    if (n <= 0 || (size_t)n >= sizeof(sa.sun_path)) return -1;

    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    g_sync_fd = fd;
    return fd;
}

// Waits cleanly via poll() (zero spinning) until vine_wl reports that the
// previous GPU buffer is no longer scanning out on the host display.
static void wait_host_release(uint32_t resource, int timeout_ms) {
    if (resource == 0) return;
    int fd = sync_connect();
    if (fd < 0) return;

    ssize_t sent;
    do {
        sent = send(fd, &resource, sizeof(resource), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent != (ssize_t)sizeof(resource)) {
        sync_disconnect();
        return;
    }

    const int64_t deadline = monotonic_ms() + timeout_ms;
    uint8_t buf[4];
    size_t have = 0;
    for (;;) {
        const int64_t left = deadline - monotonic_ms();
        if (left <= 0) return;
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        const int pr = poll(&pfd, 1, (int)left);
        if (pr < 0) {
            if (errno == EINTR) continue;
            sync_disconnect();
            return;
        }
        if (pr == 0) return;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            sync_disconnect();
            return;
        }
        const ssize_t r = recv(fd, buf + have, sizeof(buf) - have, MSG_DONTWAIT);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            sync_disconnect();
            return;
        }
        if (r == 0) {
            sync_disconnect();
            return;
        }
        have += (size_t)r;
        if (have == sizeof(buf)) {
            uint32_t ack = 0;
            memcpy(&ack, buf, sizeof(ack));
            have = 0;
            if (ack == resource) return;
        }
    }
}

// Wait on a guest acquire sync_file fd using poll() (zero spinning) and consume it.
static void wait_and_close_acquire_fence(int fd, int timeout_ms) {
    if (fd < 0) return;
    const int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        const int64_t left = deadline - monotonic_ms();
        if (left <= 0) break;
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        const int pr = poll(&pfd, 1, (int)left);
        if (pr < 0 && errno == EINTR) continue;
        break;
    }
    close(fd);
}

// ---- HWC1 prepare/set wrapper state ----
#define HANDLE_CACHE_CAP 32

typedef struct {
    const vine_native_handle_t* ptr;
    uint32_t host_handle;
} handle_entry_t;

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

static uint32_t g_prev_device_resource = 0;
static uint32_t g_prev2_device_resource = 0;
static bool g_prev_was_passthrough = false;
static handle_entry_t g_handle_cache[HANDLE_CACHE_CAP];
static size_t g_handle_cache_count = 0;

static void clear_handle_cache(void) { g_handle_cache_count = 0; }

// Returns true if handle pointer was previously mapped to a different GPU resource
// (allocator reused the native_handle_t* address), requiring HWC_GEOMETRY_CHANGED
// so hwcomposer.waydroid.so flushes its pointer-keyed buffer_map.
static bool check_and_record_handle(const vine_native_handle_t* ptr, uint32_t host_handle) {
    for (size_t i = 0; i < g_handle_cache_count; ++i) {
        if (g_handle_cache[i].ptr == ptr) {
            if (g_handle_cache[i].host_handle != host_handle) {
                clear_handle_cache();
                g_handle_cache[0].ptr = ptr;
                g_handle_cache[0].host_handle = host_handle;
                g_handle_cache_count = 1;
                return true;
            }
            return false;
        }
    }
    if (g_handle_cache_count >= HANDLE_CACHE_CAP) {
        clear_handle_cache();
        g_handle_cache[0].ptr = ptr;
        g_handle_cache[0].host_handle = host_handle;
        g_handle_cache_count = 1;
        return true;
    }
    g_handle_cache[g_handle_cache_count].ptr = ptr;
    g_handle_cache[g_handle_cache_count].host_handle = host_handle;
    ++g_handle_cache_count;
    return false;
}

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

    vine_hwc_display_contents_1_t* d0 = (numDisplays >= 1 && displays) ? displays[0] : NULL;
    vine_gpu_handle_info_t gpu_info;
    const bool is_device_passthrough =
        d0 && d0->numHwLayers == 2 &&
        d0->hwLayers[0].compositionType == VINE_HWC_OVERLAY &&
        d0->hwLayers[1].compositionType == VINE_HWC_FRAMEBUFFER_TARGET &&
        vine_hwc_can_passthrough(d0, &gpu_info);

    if (!is_device_passthrough) {
        uint32_t wait_prev = 0;
        uint32_t orig_flags = 0;
        bool forced_geom = false;
        pthread_mutex_lock(&g_hwc_lock);
        if (g_prev_was_passthrough) {
            wait_prev = g_prev2_device_resource;
            g_prev_device_resource = 0;
            g_prev2_device_resource = 0;
            g_prev_was_passthrough = false;
            clear_handle_cache();
            if (d0) {
                orig_flags = d0->flags;
                d0->flags |= VINE_HWC_GEOMETRY_CHANGED;
                forced_geom = true;
            }
        } else if (d0 && (d0->flags & VINE_HWC_GEOMETRY_CHANGED)) {
            clear_handle_cache();
        }
        pthread_mutex_unlock(&g_hwc_lock);

        const int rc = real_set(dev, numDisplays, displays);
        if (forced_geom && d0) d0->flags = orig_flags;
        if (wait_prev != 0) wait_host_release(wait_prev, 25);
        return rc;
    }

    // Single-layer fullscreen DEVICE passthrough path:
    // 1. Wait on the game layer's acquire fence so host display never reads an
    //    unfinished frame.
    const int acquire_fd = d0->hwLayers[0].acquireFenceFd;
    d0->hwLayers[0].acquireFenceFd = -1;
    wait_and_close_acquire_fence(acquire_fd, 500);

    // 2. Track pointer reuse & mode transitions so hwcomposer.waydroid.so clears
    //    its pointer-keyed wl_buffer map whenever a handle address is recycled.
    bool need_geom_clear = false;
    pthread_mutex_lock(&g_hwc_lock);
    if (!g_prev_was_passthrough || (d0->flags & VINE_HWC_GEOMETRY_CHANGED)) {
        clear_handle_cache();
        need_geom_clear = true;
    }
    if (check_and_record_handle(d0->hwLayers[0].handle, gpu_info.host_handle)) {
        need_geom_clear = true;
    }
    pthread_mutex_unlock(&g_hwc_lock);

    // 3. Temporarily present layer 0 through HWC_FRAMEBUFFER_TARGET so
    //    hwcomposer.waydroid.so reuses its existing Wayland/android_wlegl/
    //    wp_presentation path untouched. HWC2On1Adapter::Display::set()
    //    unconditionally dups mClientTarget.acquireFence into hwLayers[1] even
    //    in DEVICE mode; close it here so no eventfd leaks.
    const vine_hwc_layer_1_t saved_layer0 = d0->hwLayers[0];
    const vine_hwc_layer_1_t saved_target = d0->hwLayers[1];
    const uint32_t saved_flags = d0->flags;
    if (saved_target.acquireFenceFd >= 0) close(saved_target.acquireFenceFd);

    if (need_geom_clear) d0->flags |= VINE_HWC_GEOMETRY_CHANGED;
    d0->hwLayers[1].handle = saved_layer0.handle;
    d0->hwLayers[1].transform = saved_layer0.transform;
    d0->hwLayers[1].blending = saved_layer0.blending;
    d0->hwLayers[1].sourceCropf = saved_layer0.sourceCropf;
    d0->hwLayers[1].displayFrame = saved_layer0.displayFrame;
    d0->hwLayers[1].visibleRegionScreen = saved_layer0.visibleRegionScreen;
    d0->hwLayers[1].acquireFenceFd = -1;
    d0->hwLayers[1].releaseFenceFd = -1;
    d0->hwLayers[1].planeAlpha = saved_layer0.planeAlpha;

    const int rc = real_set(dev, numDisplays, displays);

    const int target_release_fd = d0->hwLayers[1].releaseFenceFd;
    d0->flags = saved_flags;
    d0->hwLayers[0] = saved_layer0;
    d0->hwLayers[1] = saved_target;
    d0->hwLayers[0].acquireFenceFd = -1;
    d0->hwLayers[0].releaseFenceFd = target_release_fd;
    d0->hwLayers[1].acquireFenceFd = -1;
    d0->hwLayers[1].releaseFenceFd = -1;

    // 4. Pipelined release barrier: wait on frame N-2 (or N-1 on a 2-buffer
    //    swapchain) so triple-buffered 60 FPS games never stall for host VSync
    //    N+1 while still bounding host backpressure with zero tearing.
    pthread_mutex_lock(&g_hwc_lock);
    const uint32_t wait_res = vine_hwc_select_release_wait(
        gpu_info.host_handle, &g_prev_device_resource, &g_prev2_device_resource);
    g_prev_was_passthrough = true;
    pthread_mutex_unlock(&g_hwc_lock);

    if (wait_res != 0) {
        wait_host_release(wait_res, 25);
    }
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
        g_prev_device_resource = 0;
        g_prev2_device_resource = 0;
        g_prev_was_passthrough = false;
        clear_handle_cache();
        sync_disconnect();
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
        g_prev_device_resource = 0;
        g_prev2_device_resource = 0;
        g_prev_was_passthrough = false;
        clear_handle_cache();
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
