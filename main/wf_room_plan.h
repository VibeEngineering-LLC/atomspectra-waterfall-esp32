#pragma once
// F02: is the result of esp_littlefs_info() usable as "free space"? Host-pure.
// On a traversal error lfs_fs_size() returns a negative code; esp_littlefs casts it to an
// unsigned block count and clamps it, so the failure looks like "used == total" with ESP_OK.
// A really full partition is told apart by the registry: segments plus the kept reserve
// must account for the whole partition.
#include <stdbool.h>
#include <stdint.h>

// F14: age limit of an open segment, max(base, 4 * interval): at slow intervals a fixed hour
// would give a file per row and the 256-file registry would run out long before the space.
static inline int64_t wf_seg_max_age_us(uint32_t base_sec, uint32_t interval_sec)
{
    uint64_t four = 4ull * interval_sec;
    return (int64_t)(four > base_sec ? four : base_sec) * 1000000;
}

static inline bool wf_free_trusted(uint64_t total, uint64_t used, uint64_t seg_bytes, uint64_t need)
{
    if (total == 0 || used > total) return false;
    if (used == total) return seg_bytes + need >= total;
    return true;
}
