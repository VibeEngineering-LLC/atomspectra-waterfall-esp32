#pragma once
/* ASWA prefixes each ASWS packet with the number of source rows consumed.
 * A time bucket may span packets. Split before a sum overflows uint16,
 * on a discontinuity, and at the end of each bounded history request. */
#include "wf_seg_info.h"
#include "wf_v7_read.h"

typedef struct {
    uint16_t *sum;
    uint32_t span, origin, step, count;
    wf_v7_record_t packet;  /* first sequence, last end, total whole seconds */
    int64_t slot;
} wf_agg_t;

static inline int64_t wf_agg_slot(const wf_agg_t *a, uint32_t end)
{
    int64_t x = 2 * ((int64_t)end - a->origin) - a->step;
    int64_t width = 2 * (int64_t)a->span;
    return x / width - (x % width < 0);
}

static inline bool wf_agg_split(const wf_agg_t *a, const wf_v7_record_t *r,
                                const uint16_t *row, unsigned channels)
{
    if (!a->count) return false;
    uint32_t end = wf_seg_end_sec(r->end_ticks);
    uint32_t dur = wf_seg_dur_sec(r->duration_us);
    uint32_t prev = wf_seg_end_sec(a->packet.end_ticks);
    if (!prev || !end || !dur || !a->packet.duration_us ||
        r->session != a->packet.session || r->seq != (uint64_t)a->packet.seq + a->count ||
        wf_agg_slot(a,end) != a->slot || end <= prev || end - prev != dur ||
        dur > UINT32_MAX - wf_seg_dur_sec(a->packet.duration_us)) return true;
    for (unsigned i=0; i<channels; ++i)
        if ((unsigned)a->sum[i] + row[i] > UINT16_MAX) return true;
    return false;
}

static inline void wf_agg_push(wf_agg_t *a, const wf_v7_record_t *r,
                              const uint16_t *row, unsigned channels)
{
    if (!a->count) {
        a->packet = *r;
        a->packet.duration_us = 0;
        a->slot = wf_agg_slot(a,wf_seg_end_sec(r->end_ticks));
        memcpy(a->sum,row,channels*sizeof(*row));
    } else {
        for (unsigned i=0; i<channels; ++i) a->sum[i] += row[i];
    }
    a->packet.end_ticks = r->end_ticks;
    a->packet.duration_us += (uint64_t)wf_seg_dur_sec(r->duration_us)*1000000u;
    ++a->count;
}
