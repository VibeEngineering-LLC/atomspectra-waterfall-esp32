#pragma once

#include "wf_ref_plan.h"
#include <string.h>

/* Device live seconds, not wall time. Only a published row has a duration/count. */
typedef struct {
    const char *state;
    uint32_t from_s, to_s, dur_s, counts;
} wf_recover_t;

/* A restored snapshot can be valid before USB starts. Commit count is reset at
 * boot and advances only after publication of a complete histogram. */
static inline bool wf_recover_live(uint32_t commits, bool valid)
{
    return commits != 0 && valid;
}

/* REF1 (including sd18.2) has no serial number. Compare available metadata,
 * and independently require a continuation of every cumulative channel.
 * A valid REF1 is the only alternative to resync when current.bin is absent. */
static inline bool wf_recover_check(wf_recover_t *r, const wf_ref_hdr_t *ref,
        const uint32_t *prev, const uint32_t *live, size_t n,
        uint32_t end, uint32_t total, bool reset,
        const char *saved_serial, const char *live_serial)
{
    *r = (wf_recover_t){ .state = "invalid_ref", .to_s = end };
    if (!ref || !prev || !live || !n || n != ref->channels) return false;
    r->from_s = ref->prev_time;
    if (!ref->prev_time && !ref->prev_total) return false;
    if (reset) { r->state = "reset"; return false; }
    if (saved_serial && *saved_serial && live_serial && *live_serial &&
        strcmp(saved_serial, live_serial)) { r->state = "serial_mismatch"; return false; }
    if (end < ref->prev_time || total < ref->prev_total) {
        r->state = "rollback"; return false;
    }
    if (end == ref->prev_time) { r->state = "no_interval"; return false; }
    /* The existing ring, unlike the ASWF7 time field, stores uint16 seconds. */
    if (end - ref->prev_time > UINT16_MAX) { r->state = "duration_overflow"; return false; }
    uint64_t before = 0, delta = 0;
    for (size_t i = 0; i < n; ++i) {
        if (live[i] < prev[i]) { r->state = "channel_rollback"; return false; }
        uint32_t d = live[i] - prev[i];
        if (d > UINT16_MAX) { r->state = "channel_overflow"; return false; }
        before += prev[i];
        delta += d;
    }
    /* Spectrum totals are the low 32 bits of the channel sum. */
    if ((uint32_t)before != ref->prev_total || delta != total - ref->prev_total) {
        r->state = "count_mismatch"; return false;
    }
    r->state = "recovered";
    r->dur_s = end - ref->prev_time;
    r->counts = (uint32_t)delta;
    return true;
}
