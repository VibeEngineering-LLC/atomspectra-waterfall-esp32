#pragma once
/* 1.2.45: per-segment record info for the page's record list.
 * Fed with every readable row of a segment (boot scan of an existing file, or every row the
 * writer appends to the open file). Times are unix seconds of the row END; 0 = unknown time.
 * step = duration (s) of the newest row whose seq != 0: the first row of a session (seq 0)
 * may carry the time of a reboot gap, so it sets step only while no other row is known. */
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    uint32_t session, first_seq, t_first, t_last, step, rows;
} wf_seg_info_t;

static inline uint32_t wf_seg_end_sec(int64_t end_ticks)
{
    if (end_ticks == INT64_MIN || end_ticks < 0) return 0;
    int64_t q = end_ticks / INT64_C(10000000);
    if (q > (int64_t)UINT32_MAX) return UINT32_MAX;
    return (uint32_t)q;
}

static inline uint32_t wf_seg_dur_sec(uint64_t dur_us)
{
    if (dur_us > (uint64_t)UINT32_MAX * 1000000u) return UINT32_MAX;
    return (uint32_t)(dur_us / 1000000u);
}

static inline void wf_seg_info_reset(wf_seg_info_t *i)
{
    i->session = 0;
    i->first_seq = 0;
    i->t_first = 0;
    i->t_last = 0;
    i->step = 0;
    i->rows = 0;
}

static inline void wf_seg_info_row(wf_seg_info_t *i, int64_t end_ticks, uint64_t dur_us, uint32_t session, uint32_t seq)
{
    uint32_t e = wf_seg_end_sec(end_ticks), d = wf_seg_dur_sec(dur_us);
    if (i->rows == 0) { i->session = session; i->first_seq = seq; i->t_first = e; }
    if (e) { if (!i->t_first) i->t_first = e; i->t_last = e; }
    if (seq != 0 || i->rows == 0) i->step = d;
    if (i->rows != UINT32_MAX) i->rows++;
}
