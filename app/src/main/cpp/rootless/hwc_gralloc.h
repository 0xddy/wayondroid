#pragma once

#include <string.h>

// In a packaged Waydroid guest both default and vine are the same GPU HAL.
// The composer uses the name to select wl_shm vs android_wlegl. Only translate
// the default name for that process when the Vine GPU stack is actually active.
static inline int vine_hwc_gralloc(const char* key, char* value, int length,
                                   int (*read_prop)(const char*, char*, const char*)) {
    if (length != 7 || strcmp(key, "ro.hardware.gralloc") || strcmp(value, "default")) return length;
    char prop[92]; // Android PROP_VALUE_MAX
    if (read_prop("ro.vendor.vine.gpu", prop, "") != 1 || strcmp(prop, "1")) return length;
    if (read_prop("ro.hardware.vulkan", prop, "") != 9 || strcmp(prop, "gfxstream")) return length;
    memcpy(value, "vine", sizeof("vine"));
    return sizeof("vine") - 1;
}
