#pragma once

#include <stdint.h>

// Wire protocol constants for the companion `wayland-0.sync` Unix domain socket
// shared between guest `libvine_hwc_pool.so` (HWC1 passthrough shim) and host
// `libvine_wl.so` (Wayland server).
//
// Each 4-byte word carries a Kumquat GPU resource id in the low 30 bits and
// mode flags in the top 2 bits, optionally accompanied by 1 or 2 SCM_RIGHTS fds:
//   - ACQUIRE_ONLY_BIT set: fd[0] is a guest GPU acquire sync_file fd (CLIENT path).
//   - PRECOMMIT_BIT set:    fd[0] is a non-consumable eventfd release fence;
//                           optional fd[1] is a guest GPU acquire sync_file fd.
//   - Neither bit set:      with fd[0], post-commit release fence (+ optional acquire fd);
//                           with no fds, synchronous wait until resource retires.
//   - MULTILAYER_MAGIC:     4-byte header (VINE_SYNC_MULTILAYER_MAGIC | count),
//                           followed in the same sendmsg by `count` (1..8)
//                           `vine_sync_layer_desc_t` structs and SCM_RIGHTS fds:
//                           for each layer i, release_ev[i] plus acquire_fd[i]
//                           if (layers[i].flags & VINE_LAYER_F_HAS_ACQUIRE).
#define VINE_SYNC_ACQUIRE_ONLY_BIT      0x80000000u
#define VINE_SYNC_PRECOMMIT_BIT         0x40000000u
#define VINE_SYNC_RESOURCE_MASK         0x3FFFFFFFu

#define VINE_SYNC_MULTILAYER_MAGIC_MASK 0xFFFF0000u
#define VINE_SYNC_MULTILAYER_MAGIC      0xC0DE0000u
#define VINE_SYNC_MAX_LAYERS            8u

#define VINE_LAYER_F_HAS_ACQUIRE        0x1u
#define VINE_LAYER_F_PREMULT            0x2u

typedef struct vine_sync_layer_desc {
    uint32_t resource;
    uint32_t buf_width;
    uint32_t buf_height;
    uint32_t format;
    int32_t  src_left;
    int32_t  src_top;
    int32_t  src_right;
    int32_t  src_bottom;
    int32_t  dst_left;
    int32_t  dst_top;
    int32_t  dst_right;
    int32_t  dst_bottom;
    uint32_t transform;
    uint32_t alpha;
    uint32_t flags;
    uint32_t reserved;
} vine_sync_layer_desc_t;

#ifdef __cplusplus
static_assert(sizeof(vine_sync_layer_desc_t) == 64, "vine_sync_layer_desc_t must be 64 bytes");
#else
_Static_assert(sizeof(vine_sync_layer_desc_t) == 64, "vine_sync_layer_desc_t must be 64 bytes");
#endif
