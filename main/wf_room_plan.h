#pragma once
// F02: is the result of esp_littlefs_info() usable as "free space"? Host-pure.
// On a traversal error lfs_fs_size() returns a negative code; esp_littlefs casts it to an
// unsigned block count and clamps it, so the failure looks like "used == total" with ESP_OK.
// A really full partition is told apart by the registry: segments plus the kept reserve
// must account for the whole partition.
#include <stdbool.h>
#include <stdint.h>

static inline bool wf_free_trusted(uint64_t total, uint64_t used, uint64_t seg_bytes, uint64_t need)
{
    if (total == 0 || used > total) return false;
    if (used == total) return seg_bytes + need >= total;
    return true;
}
