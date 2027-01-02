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
#define VINE_SYNC_ACQUIRE_ONLY_BIT 0x80000000u
#define VINE_SYNC_PRECOMMIT_BIT    0x40000000u
#define VINE_SYNC_RESOURCE_MASK    0x3FFFFFFFu
