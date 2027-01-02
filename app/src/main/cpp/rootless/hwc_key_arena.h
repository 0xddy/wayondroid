#pragma once

#include "hwc_passthrough.h"

#include <stdint.h>

// Monotonic demand-paged arena of 128-byte native_handle_t key slots so each
// distinct Kumquat host_handle presents a never-reused pointer address to
// hwcomposer.waydroid.so (whose single-window buffer_map is pointer-keyed and
// never cleared on HWC_GEOMETRY_CHANGED).
__attribute__((visibility("hidden")))
const vine_native_handle_t* vine_hwc_key_arena_resolve(const vine_native_handle_t* src,
                                                       uint32_t host_handle,
                                                       void** new_slot_out);

__attribute__((visibility("hidden")))
void vine_hwc_key_arena_commit(uint32_t host_handle, void* new_slot);

__attribute__((visibility("hidden")))
void vine_hwc_key_arena_reset(void);
