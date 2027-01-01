// The Waydroid HWC and the vendor composer service share a HIDL process.
// libhidlbase aborts if the second pool request shrinks the running pool.
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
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

// Loaded by vendor.hwcomposer-2-1 only. Leave the global properties and
// unrelated callers of libcutils untouched.
#include "hwc_gralloc.h"
#include <sys/system_properties.h>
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
