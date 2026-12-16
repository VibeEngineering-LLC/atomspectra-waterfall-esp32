#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* ── период fsync (монотонное время) ── */
#define WF_FSYNC_PERIOD_US ((int64_t)60 * 1000000)

static inline bool wf_fsync_due(int64_t now_us, int64_t last_us)
{
    return now_us - last_us >= WF_FSYNC_PERIOD_US;
}

/* ── биты ошибок финализации ── */
#define WF_FIN_FFLUSH        0x01u
#define WF_FIN_FSYNC         0x02u
#define WF_FIN_FCLOSE        0x04u
#define WF_FIN_SIZE          0x08u
#define WF_FIN_ROW_WRITE     0x10u
#define WF_FIN_ROW_FSYNC     0x20u
#define WF_FIN_NOT_FINALIZED 0x40u

static inline uint32_t wf_fin_err_bits(uint32_t row_bits, int fflush_rc, int fsync_rc, int fclose_rc,
                                       bool stat_ok, uint32_t actual_size, uint32_t expected_size)
{
    uint32_t r = row_bits;
    if (fflush_rc != 0) r |= WF_FIN_FFLUSH;
    if (fsync_rc != 0) r |= WF_FIN_FSYNC;
    if (fclose_rc != 0) r |= WF_FIN_FCLOSE;
    if (!stat_ok || actual_size != expected_size) r |= WF_FIN_SIZE;
    return r;
}

static inline bool wf_fin_ok(uint32_t err)
{
    return (err & (WF_FIN_FFLUSH | WF_FIN_FSYNC | WF_FIN_FCLOSE | WF_FIN_SIZE)) == 0;
}

static inline uint32_t wf_rows_from_size(uint32_t size, uint32_t prefix, uint32_t stride)
{
    if (stride == 0u || size <= prefix) return 0u;
    return (size - prefix) / stride;
}

/* ── backoff при неудачном открытии сегмента ── */
typedef struct {
    uint32_t fails;
    int64_t  next_try_us;
} wf_open_backoff_t;

static inline bool wf_open_may_try(const wf_open_backoff_t *b, int64_t now_us)
{
    return b->fails == 0u || now_us >= b->next_try_us;
}

static inline void wf_open_result(wf_open_backoff_t *b, bool ok, int64_t now_us)
{
    if (ok) {
        b->fails = 0u;
        b->next_try_us = 0;
        return;
    }
    static const int64_t delays[] = {1, 2, 4, 8, 16, 30};
    uint32_t i = (b->fails < 5u) ? b->fails : 5u;
    b->next_try_us = now_us + delays[i] * 1000000LL;
    if (b->fails < 1000u) b->fails++;
}

/* ── порядок открытия сегмента: header → baseline → flush → commit ── */
typedef struct {
    bool (*write_header)(void *ctx);
    bool (*write_baseline)(void *ctx);
    bool (*flush)(void *ctx);
    void (*commit)(void *ctx, uint32_t seg_seq);
    void (*abort_open)(void *ctx);
} wf_open_ops_t;

static inline bool wf_seg_open_run(const wf_open_ops_t *o, void *ctx, uint32_t *seg_seq)
{
    (*seg_seq)++;
    if (!o->write_header(ctx) || !o->write_baseline(ctx) || !o->flush(ctx)) {
        o->abort_open(ctx);
        (*seg_seq)--;
        return false;
    }
    o->commit(ctx, *seg_seq);
    return true;
}

/* --- part 2: row delta, skip logic, segment params, epoch, status buf --- */

/* row delta with per-channel saturation count and overflow accumulator */
static inline uint16_t wf_row_delta_sat(uint32_t live, uint32_t prev, bool reset, uint16_t *sat_ch, uint32_t *sat_lost)
{
    int64_t d = (int64_t)live - (reset ? 0 : (int64_t)prev);
    if (d < 0) return 0;
    if (d > 65535) {
        (*sat_ch)++;
        uint32_t over = (uint32_t)(d - 65535);
        if (over > UINT32_MAX - *sat_lost)
            *sat_lost = UINT32_MAX;
        else
            *sat_lost += over;
        return 65535;
    }
    return (uint16_t)d;
}

/* after a device reset, drop an all-zero row if no valid snapshot exists yet */
static inline bool wf_row_skip_zero(bool snap_valid, const uint16_t *row, size_t channels)
{
    if (snap_valid) return false;
    for (size_t i = 0; i < channels; i++)
        if (row[i] != 0) return false;
    return true;
}

/* an open segment must be closed when the interval or calibration table changed */
static inline bool wf_seg_params_changed(uint32_t seg_interval, uint32_t cur_interval,
        bool seg_has_cal, const double *seg_cal, bool cur_has_cal, const double *cur_cal, size_t n)
{
    if (seg_interval != cur_interval) return true;
    if (seg_has_cal != cur_has_cal) return true;
    if (seg_has_cal && memcmp(seg_cal, cur_cal, n * sizeof(double)) != 0) return true;
    return false;
}

/* a row copied from the ring buffer belongs to the current recording epoch */
static inline bool wf_row_is_current(uint32_t row_epoch, uint32_t cur_epoch)
{
    return row_epoch == cur_epoch;
}

/* fixed buffer size for /api/waterfall/status JSON response */
#define WF_STATUS_BUF 1344
