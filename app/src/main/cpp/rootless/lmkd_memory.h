#pragma once

#include <limits.h>

/* statm reports pages, /proc/meminfo and the guest budget use KiB.
 * A saturated total preserves the over-budget comparison on overflow. */
static inline long lmkd_private_kb(long resident, long shared, long page_kb)
{
    if (resident < 0 || shared < 0 || page_kb <= 0) return -1;
    if (resident <= shared) return 0;
    long pages = resident - shared;
    return pages > LONG_MAX / page_kb ? LONG_MAX : pages * page_kb;
}

static inline long lmkd_total_kb(long used, long kb)
{
    return kb > LONG_MAX - used ? LONG_MAX : used + kb;
}
