#pragma once

#include <stdint.h>
#include <linux/ioctl.h>

/* Android common kernel's fd-returning ION ABI. The Android NDK does not
 * ship this retired UAPI. Never assume a vendor-specific heap id or name. */
struct tawc_ion_heap {
    char name[32];
    uint32_t type, id, reserved[3];
};
struct tawc_ion_query {
    uint32_t count, reserved;
    uint64_t entries;
    uint32_t pad[2];
};
struct tawc_ion_allocation {
    uint64_t length;
    uint32_t mask, flags, fd, unused;
};
#define TAWC_ION_QUERY _IOWR('I', 8, struct tawc_ion_query)
#define TAWC_ION_ALLOC _IOWR('I', 0, struct tawc_ion_allocation)
#define TAWC_ION_CACHED 1u
#define TAWC_ION_MAX_HEAPS 32u

/* Only ION_HEAP_TYPE_SYSTEM (0) is suitable. In particular, do not ask
 * the kernel to pick from a mask that includes contiguous or secure heaps. */
static inline uint32_t tawc_ion_system_mask(const struct tawc_ion_heap *heaps, uint32_t count)
{
    if (count > TAWC_ION_MAX_HEAPS) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (heaps[i].type == 0 && heaps[i].id < 32) return 1u << heaps[i].id;
    }
    return 0;
}
