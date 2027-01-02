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
#include <sys/eventfd.h>
#include <sys/mman.h>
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
typedef int (*set_fn)(const char*, const char*);
static pthread_once_t lookup_once = PTHREAD_ONCE_INIT;
static get_fn get_property;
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
    get_property = (get_fn)dlsym(RTLD_NEXT, "property_get");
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

#define VINE_SYNC_ACQUIRE_ONLY_BIT 0x80000000u
#define VINE_SYNC_PRECOMMIT_BIT 0x40000000u
#define VINE_SYNC_RESOURCE_MASK 0x3FFFFFFFu

static bool send_sync_fences(uint32_t resource_word, const int* fds, size_t n_fds) {
    if ((resource_word & VINE_SYNC_RESOURCE_MASK) == 0 || !fds || n_fds == 0 || n_fds > 2) {
        return false;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int sfd = sync_connect();
        if (sfd < 0) return false;
        struct iovec iov = {.iov_base = &resource_word, .iov_len = sizeof(resource_word)};
        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int) * 2)];
        } ctrl;
        memset(&ctrl, 0, sizeof(ctrl));
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctrl.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * n_fds);
        struct cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * n_fds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * n_fds);

        ssize_t sent;
        do {
            sent = sendmsg(sfd, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
        } while (sent < 0 && errno == EINTR);
        if (sent == (ssize_t)sizeof(resource_word)) return true;
        sync_disconnect();
    }
    return false;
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
// Monotonic demand-paged arena of 128-byte native_handle_t key slots so each
// distinct Kumquat host_handle presents a never-reused pointer address to
// hwcomposer.waydroid.so (whose single-window buffer_map is pointer-keyed and
// never cleared on HWC_GEOMETRY_CHANGED).
#define KEY_ARENA_SLOTS_PER_CHUNK 8192u
#define KEY_ARENA_CHUNK_BYTES (KEY_ARENA_SLOTS_PER_CHUNK * VINE_HANDLE_KEY_SLOT_BYTES)

typedef struct key_arena_chunk {
    struct key_arena_chunk* next;
    uint8_t* base;
    size_t used_slots;
} key_arena_chunk_t;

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

static vine_device_key_cache_t g_device_keys;
static key_arena_chunk_t* g_key_arena = NULL;

// Caller holds g_hwc_lock. Returns a brand-new, never-reused 128-byte slot.
static void* alloc_unique_handle_slot_locked(void) {
    if (!g_key_arena || g_key_arena->used_slots >= KEY_ARENA_SLOTS_PER_CHUNK) {
        key_arena_chunk_t* chunk = (key_arena_chunk_t*)calloc(1, sizeof(*chunk));
        if (!chunk) return NULL;
        void* mem = mmap(NULL, KEY_ARENA_CHUNK_BYTES, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) {
            free(chunk);
            return NULL;
        }
        chunk->base = (uint8_t*)mem;
        chunk->used_slots = 0;
        chunk->next = g_key_arena;
        g_key_arena = chunk;
    }
    void* slot = g_key_arena->base + (g_key_arena->used_slots * VINE_HANDLE_KEY_SLOT_BYTES);
    ++g_key_arena->used_slots;
    return slot;
}

static void reset_device_key_cache_locked(void) {
    memset(&g_device_keys, 0, sizeof(g_device_keys));
}

// Maps a Kumquat host_handle to a stable, never-reused native_handle_t* slot
// and refreshes the slot's copied bytes from src on every frame so both cache
// misses and hits see live fds/ints while hwcomposer.waydroid.so's pointer-keyed
// buffer_map stays collision-free across app force-stop/relaunch and reallocs.
static const vine_native_handle_t* resolve_stable_gpu_handle(const vine_native_handle_t* src,
                                                             uint32_t host_handle,
                                                             void** new_slot_out) {
    *new_slot_out = NULL;
    if (!src || host_handle == 0) return src;
    pthread_mutex_lock(&g_hwc_lock);
    void* slot = vine_device_key_find(&g_device_keys, host_handle);
    bool created = false;
    if (!slot) {
        slot = alloc_unique_handle_slot_locked();
        created = (slot != NULL);
    }
    const bool copied =
        slot && vine_copy_native_handle_to_slot(slot, VINE_HANDLE_KEY_SLOT_BYTES, src);
    pthread_mutex_unlock(&g_hwc_lock);
    if (!copied) return src;
    if (created) *new_slot_out = slot;
    return (const vine_native_handle_t*)slot;
}

static void commit_stable_gpu_handle(uint32_t host_handle, void* new_slot) {
    if (!new_slot || host_handle == 0) return;
    pthread_mutex_lock(&g_hwc_lock);
    vine_device_key_insert(&g_device_keys, host_handle, new_slot);
    pthread_mutex_unlock(&g_hwc_lock);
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
                    send_sync_fences(fb_info.host_handle | VINE_SYNC_ACQUIRE_ONLY_BIT,
                                     &target->acquireFenceFd, 1)) {
                    close(target->acquireFenceFd);
                    target->acquireFenceFd = -1;
                }
                const vine_native_handle_t* saved_handle = target->handle;
                void* new_slot = NULL;
                target->handle = resolve_stable_gpu_handle(saved_handle, fb_info.host_handle, &new_slot);
                const int rc = real_set(dev, numDisplays, displays);
                target->handle = saved_handle;
                if (rc == 0) commit_stable_gpu_handle(fb_info.host_handle, new_slot);
                return rc;
            }
        }
        return real_set(dev, numDisplays, displays);
    }

    // Single-layer fullscreen DEVICE passthrough path:
    // 1. Pre-register the non-consumable eventfd release fence AND forward the
    //    game's GPU acquire sync_file fd to vine_wl -> DisplayBridge -> host
    //    SurfaceFlinger in one SCM_RIGHTS sendmsg so neither hwc_set() nor
    //    SurfaceFlinger stalls waiting for the GPU to finish rendering.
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
        fences_forwarded = send_sync_fences(
            gpu_info.host_handle | VINE_SYNC_PRECOMMIT_BIT, send_fds, n_fds);
        if (!fences_forwarded) {
            close(release_ev);
            release_ev = -1;
        }
    }
    if (fences_forwarded) {
        if (acquire_fd >= 0) close(acquire_fd);
    } else {
        // Fallback when wayland-0.sync is unavailable: wait safely before present.
        wait_and_close_acquire_fence(acquire_fd, 500);
    }

    // 2. Map this Kumquat host_handle to a stable, never-reused native_handle_t*
    //    slot so hwcomposer.waydroid.so's pointer-keyed buffer_map hits on
    //    steady-state swapchain frames and ALWAYS misses on brand-new buffers
    //    after an app force-stop/relaunch (even when scudo reuses heap addresses).
    void* new_key_slot = NULL;
    const vine_native_handle_t* key_handle =
        resolve_stable_gpu_handle(d0->hwLayers[0].handle, gpu_info.host_handle, &new_key_slot);

    // 3. Temporarily present layer 0 through HWC_FRAMEBUFFER_TARGET so
    //    hwcomposer.waydroid.so reuses its existing Wayland/android_wlegl/
    //    wp_presentation path untouched. HWC2On1Adapter::Display::set()
    //    unconditionally dups mClientTarget.acquireFence into hwLayers[1] even
    //    in DEVICE mode; close it here so no eventfd leaks.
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

    if (rc == 0) commit_stable_gpu_handle(gpu_info.host_handle, new_key_slot);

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
        reset_device_key_cache_locked();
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
        reset_device_key_cache_locked();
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
