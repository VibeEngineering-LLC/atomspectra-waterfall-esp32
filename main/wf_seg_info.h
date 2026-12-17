#pragma once
/* 1.2.45: per-segment record info for the page's record list.
 * Fed with every readable row of a segment (boot scan of an existing file, or every row the
 * writer appends to the open file): the same rows give the same values on both paths, so a
 * segment keeps its record info across a reboot (second pass F-A). Times are unix seconds of
 * the row END; 0 = unknown time.
 * step (audit F1): a row length confirmed by the next row of the same session (two equal lengths
 * in a row, seq != 0), else the first length of a seq != 0 row (jitter or a short last row does
 * not move it), else the length of the first row. A seq 0 row carries the gap of a reboot or a
 * Start and a 0 s row carries no length. */
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    uint32_t session, first_seq, t_first, t_last, step, rows;
    uint32_t cand;       /* length (s) of the previous seq != 0 row, 0 = none */
    uint32_t first_len;  /* first length (s) of a seq != 0 row, 0 = none yet */
    bool     firm;       /* step confirmed by two equal lengths */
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
    i->cand = 0;
    i->first_len = 0;
    i->firm = false;
}

/* t_last is the latest row end seen (audit F8: a clock step back must not shorten the record). */
static inline void wf_seg_info_row(wf_seg_info_t *i, int64_t end_ticks, uint64_t dur_us,
                                   uint32_t session, uint32_t seq)
{
    uint32_t e = wf_seg_end_sec(end_ticks), d = wf_seg_dur_sec(dur_us);
    if (i->rows == 0) { i->session = session; i->first_seq = seq; i->t_first = e; }
    if (e) { if (!i->t_first) i->t_first = e; if (e > i->t_last) i->t_last = e; }
    if (seq != 0 && d != 0 && d == i->cand) { i->step = d; i->firm = true; }
    if (seq != 0 && d != 0 && !i->first_len) i->first_len = d;
    if (!i->firm) i->step = i->first_len ? i->first_len : (i->rows == 0 ? d : i->step);
    if (seq != 0 && d != 0) i->cand = d;
    else if (seq == 0) i->cand = 0;
    if (i->rows != UINT32_MAX) i->rows++;
}

/* Step the registry shows for the OPEN segment: until a seq != 0 row has a length, the writer's
 * interval (audit F1: the first row of a session carries the reboot gap). A finished segment shows
 * i->step, which a boot scan of the same file computes identically (second pass F-A). */
static inline uint32_t wf_seg_info_open_step(const wf_seg_info_t *i, uint32_t interval)
{
    return (!i->first_len && interval) ? interval : i->step;
}
