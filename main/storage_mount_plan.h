#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define STORAGE_SB_BLOCK    4096u
#define STORAGE_SB_BLOCKS   2u
#define STORAGE_MOUNT_RETRIES 2

typedef enum {
    STORAGE_SIG_ABSENT,
    STORAGE_SIG_PRESENT,
    STORAGE_SIG_UNKNOWN
} storage_sig_t;

typedef enum {
    STORAGE_OK,
    STORAGE_FORMATTED,
    STORAGE_MOUNT_FAILED,
    STORAGE_FORMAT_FAILED
} storage_state_t;

typedef struct {
    int           (*mount)(void *ctx);
    storage_sig_t (*signature)(void *ctx);
    int           (*format)(void *ctx);
    void          (*pause)(void *ctx);
} storage_mount_ops_t;

/* Returns true if the 8-byte pattern "littlefs" appears anywhere in buf. */
static inline bool storage_block_has_sig(const uint8_t *buf, size_t len)
{
    static const uint8_t sig[] = "littlefs";
    if (len < 8)
        return false;
    for (size_t i = 0; i + 8 <= len; i++) {
        if (memcmp(buf + i, sig, 8) == 0)
            return true;
    }
    return false;
}

/* Human-readable name for a storage state. */
static inline const char *storage_state_str(storage_state_t s)
{
    switch (s) {
    case STORAGE_OK:            return "ok";
    case STORAGE_FORMATTED:     return "formatted";
    case STORAGE_MOUNT_FAILED:  return "mount_failed";
    case STORAGE_FORMAT_FAILED: return "format_failed";
    }
    return "unknown";
}

/*
 * Host-pure mount decision logic.
 * An archive (signature PRESENT or UNKNOWN) is NEVER formatted.
 * Only a partition with STORAGE_SIG_ABSENT may be auto-formatted.
 */
static inline storage_state_t storage_mount_run(const storage_mount_ops_t *o,
                                                void *ctx,
                                                int *err)
{
    /* 1. Initial mount attempt. */
    *err = o->mount(ctx);
    if (*err == 0)
        return STORAGE_OK;

    /* 2. Probe superblock signature. */
    storage_sig_t sig = o->signature(ctx);

    if (sig == STORAGE_SIG_ABSENT) {
        /* Never-formatted partition: safe to format. */
        *err = o->format(ctx);
        if (*err != 0)
            return STORAGE_FORMAT_FAILED;

        *err = o->mount(ctx);
        return (*err == 0) ? STORAGE_FORMATTED : STORAGE_MOUNT_FAILED;
    }

    /* 3. Signature present or unknown: retry mount, never format. */
    for (int i = 0; i < STORAGE_MOUNT_RETRIES; i++) {
        o->pause(ctx);
        *err = o->mount(ctx);
        if (*err == 0)
            return STORAGE_OK;
    }

    return STORAGE_MOUNT_FAILED;
}
