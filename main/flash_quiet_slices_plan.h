#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "flash_quiet_math.h"

/* Sliced LittleFS write in post-commit quiet windows; I/O injected by caller (spectrogram.c, host test). */

typedef struct {
    void   (*wait_quiet)(void *ctx);   /* block until quiet window or give up */
    bool   (*lock)(void *ctx);         /* writer lock with timeout */
    void   (*unlock)(void *ctx);
    bool   (*can_start)(void *ctx);    /* a new slice may start now */
    size_t (*write)(void *ctx, const uint8_t *src, size_t n);  /* returns bytes written */
} flash_quiet_slices_ops_t;

/**
 * @brief Write `len` bytes from `src` in slices during quiet windows.
 *
 * Returns false on I/O error, lock failure or round limit.
 * After FLASH_QUIET_FORCE_IDLE_ROUNDS idle rounds one slice is forced.
 */
static inline bool flash_quiet_slices_write(const flash_quiet_slices_ops_t *o, void *ctx,
                                            const uint8_t *src, size_t len,
                                            size_t slice_bytes)
{
    size_t off = 0;
    int idle_rounds = 0;
    size_t max_rounds = flash_quiet_calc_max_rounds(len, slice_bytes);
    size_t rounds = 0;
    while (off < len) {
        if (++rounds > max_rounds) return false;
        o->wait_quiet(ctx);
        if (!o->lock(ctx)) return false;
        size_t before = off;
        bool force = (idle_rounds >= FLASH_QUIET_FORCE_IDLE_ROUNDS);
        while (off < len && (force || o->can_start(ctx))) {
            size_t n = len - off;
            if (n > slice_bytes) n = slice_bytes;
            size_t wr = o->write(ctx, src + off, n);
            if (wr != n) { o->unlock(ctx); return false; }
            off += wr;
            force = false;               /* at most one forced slice per outer round */
            if (!o->can_start(ctx)) break;
        }
        o->unlock(ctx);
        if (off == before) idle_rounds++; else idle_rounds = 0;
    }
    return true;
}
