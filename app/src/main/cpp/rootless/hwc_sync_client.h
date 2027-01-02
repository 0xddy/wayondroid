#pragma once

#include "../display/wayland/wl_sync_protocol.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int (*vine_prop_get_fn)(const char*, char*, const char*);

// Event-driven sync client for `wayland-0.sync` (shared between guest HWC1
// DEVICE/CLIENT passthrough and host `vine_wl`).
__attribute__((visibility("hidden")))
void vine_hwc_sync_disconnect(void);

__attribute__((visibility("hidden")))
bool vine_hwc_sync_ready(vine_prop_get_fn read_prop);

__attribute__((visibility("hidden")))
bool vine_hwc_sync_send_fences(uint32_t resource_word,
                               const int* fds,
                               size_t n_fds,
                               vine_prop_get_fn read_prop);

__attribute__((visibility("hidden")))
bool vine_hwc_sync_send_multilayer(const vine_sync_layer_desc_t* layers,
                                   size_t count,
                                   const int* fds,
                                   size_t n_fds,
                                   vine_prop_get_fn read_prop);

// Wait on a guest acquire sync_file fd using poll() (zero spinning) and consume it.
__attribute__((visibility("hidden")))
void vine_hwc_wait_and_close_acquire_fence(int fd, int timeout_ms);
