#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "aswf_v6.h"
#include "aswf_v6_hdr.h"

/* saturating addition at UINT32_MAX */
static inline uint32_t wf6_sat_add(uint32_t a, uint32_t b)
{
    uint32_t r = a + b;
    return (r < a) ? UINT32_MAX : r;
}

/* ================================================================
 * 1. writer state
 * ================================================================ */

typedef struct {
    uint32_t rec_session;
    bool     first_pending;      /* no row of this session written to flash yet */
    bool     from_restore;       /* session started by restore after reboot */
    bool     has_written;        /* at least one row of this session written */
    uint32_t last_seq;           /* row_seq of the last written row */
    uint32_t gap_causes;         /* pending cause bits 8..13 */
    uint32_t rows_lost_pending;  /* rows lost since last written row */
    uint32_t rows_lost_total;    /* status counter */
} wf6_state_t;

static inline uint32_t wf6_session_id(uint32_t rnd, uint32_t seg_seq)
{
    return rnd ^ (seg_seq * 2654435761u);
}

static inline void wf6_new_session(wf6_state_t *s, uint32_t rnd, uint32_t seg_seq, bool from_restore)
{
    uint32_t id = wf6_session_id(rnd, seg_seq);
    if (id == s->rec_session) id ^= 1u;
    s->rec_session = id;
    s->first_pending = true;
    s->from_restore = from_restore;
    s->has_written = false;
    s->last_seq = 0;
    s->gap_causes = 0;
    s->rows_lost_pending = 0;
    /* rows_lost_total is kept */
}

static inline void wf6_note_cause(wf6_state_t *s, uint32_t cause)
{
    s->gap_causes |= cause & ASWF6_F_CAUSES;
}

static inline void wf6_note_lost(wf6_state_t *s, uint32_t n, uint32_t cause)
{
    wf6_note_cause(s, cause);
    s->rows_lost_pending = wf6_sat_add(s->rows_lost_pending, n);
    s->rows_lost_total = wf6_sat_add(s->rows_lost_total, n);
}

static inline uint32_t wf6_missing(const wf6_state_t *s, uint32_t seq)
{
    uint32_t expected = s->has_written ? s->last_seq + 1u : 0u;
    return seq - expected; /* modulo 2^32 */
}

static inline bool wf6_must_close(const wf6_state_t *s, uint32_t seg_rows, uint32_t seq)
{
    /* inside one segment row_seq grows strictly by 1 */
    return seg_rows > 0 && wf6_missing(s, seq) != 0;
}

static inline uint16_t wf6_writer_flags(const wf6_state_t *s, uint32_t seq)
{
    uint16_t f = 0;
    if (s->first_pending) {
        f |= (uint16_t)ASWF6_F_SESSION_FIRST;
        if (s->from_restore) f |= (uint16_t)ASWF6_F_REBOOT_BEFORE;
    }
    if (wf6_missing(s, seq) != 0) {
        f |= (uint16_t)ASWF6_F_GAP_BEFORE;
        f |= (uint16_t)(s->gap_causes & ASWF6_F_CAUSES);
    } else {
        f |= (uint16_t)(s->gap_causes & ASWF6_F_GAP_TAIL_LOST);
    }
    return f;
}

static inline void wf6_row_written(wf6_state_t *s, uint32_t seq)
{
    s->first_pending = false;
    s->has_written = true;
    s->last_seq = seq;
    s->gap_causes = 0;
    s->rows_lost_pending = 0;
}

/* ================================================================
 * 2. producer flags (set when row is closed by acquisition task)
 * ================================================================ */

static inline uint16_t wf6_producer_flags(uint16_t sat_ch, bool device_reset,
                                          bool dev_time_back, bool clock_synced,
                                          uint16_t pending)
{
    uint16_t f = pending;
    if (sat_ch > 0) f |= (uint16_t)ASWF6_F_SAT;
    if (device_reset) f |= (uint16_t)ASWF6_F_DEVICE_RESET;
    if (dev_time_back) f |= (uint16_t)ASWF6_F_DEV_TIME_BACK;
    if (!clock_synced) f |= (uint16_t)ASWF6_F_CLOCK_UNSYNCED;
    return f;
}

/* ================================================================
 * 3. NVS blob (key "wf_seg")
 * ================================================================ */

#define WF6_BLOB_MAGIC   0x36474657u
#define WF6_FIN_OPEN     0u  /* segment opened, not finalized */
#define WF6_FIN_DONE     1u  /* finalized, fin_err valid */
#define WF6_FIN_NOT      2u  /* reboot could not finalize it */

typedef struct {
    uint32_t magic;
    uint32_t seg_seq;
    uint32_t rec_session;
    uint32_t fin_state;
    uint32_t fin_err;
    uint32_t gap_causes;
    uint32_t rows_lost_pending;
    uint32_t have_prev_lost;
    uint32_t prev_session_rows_lost;
    uint32_t have_cleared;
    uint32_t cleared_min;
    uint32_t cleared_max;
    uint32_t first_pending;
} wf6_blob_t;

static inline bool wf6_blob_usable(const wf6_blob_t *b, uint32_t seg_seq)
{
    return b->magic == WF6_BLOB_MAGIC && b->seg_seq == seg_seq;
}

static inline void wf6_blob_opened(wf6_blob_t *b, uint32_t seg_seq, uint32_t rec_session)
{
    /* segment committed: everything pending went into its header */
    memset(b, 0, sizeof(*b));
    b->magic = WF6_BLOB_MAGIC;
    b->seg_seq = seg_seq;
    b->rec_session = rec_session;
    b->fin_state = WF6_FIN_OPEN;
    b->first_pending = 1;
}

static inline void wf6_blob_finalized(wf6_blob_t *b, uint32_t fin_err)
{
    b->fin_state = WF6_FIN_DONE;
    b->fin_err = fin_err;
    b->first_pending = 0;
}

static inline void wf6_blob_not_finalized(wf6_blob_t *b)
{
    b->fin_state = WF6_FIN_NOT;
}

static inline bool wf6_blob_last_ok(const wf6_blob_t *b)
{
    /* fin_err bits: fflush(0), fsync(1), fclose(2), size(3) all clear */
    /* bit 6 (not finalized, e.g. segment dropped after a write error) also blocks */
    return b->fin_state == WF6_FIN_DONE && (b->fin_err & 0x4Fu) == 0;
}

static inline void wf6_blob_end_session(wf6_blob_t *b, uint32_t lost_rows)
{
    /* called at Start and at orderly reboot */
    if (!wf6_blob_last_ok(b)) {
        b->have_prev_lost = 0;
        b->prev_session_rows_lost = 0;
        return;
    }
    b->prev_session_rows_lost = wf6_sat_add(b->have_prev_lost ? b->prev_session_rows_lost : 0, lost_rows);
    b->have_prev_lost = 1;
}

static inline void wf6_blob_cleared(wf6_blob_t *b, uint32_t min_seq, uint32_t max_seq)
{
    if (b->have_cleared) {
        b->cleared_min = (b->cleared_min < min_seq) ? b->cleared_min : min_seq;
        b->cleared_max = (b->cleared_max > max_seq) ? b->cleared_max : max_seq;
    } else {
        b->have_cleared = 1;
        b->cleared_min = min_seq;
        b->cleared_max = max_seq;
    }
    b->gap_causes |= ASWF6_F_CLEARED;
    b->have_prev_lost = 0;
    b->prev_session_rows_lost = 0;
}

static inline void wf6_hdr_from_state(aswf6_hdr_t *h, const wf6_blob_t *b,
                                      uint32_t prev_seq, const wf6_state_t *s,
                                      uint32_t row_seq_first)
{
    /* prev_seq = seg_seq of the last committed segment */
    h->rec_session = s->rec_session;
    h->row_seq_first = row_seq_first;

    bool ok = wf6_blob_usable(b, prev_seq);
    h->gap_causes = s->gap_causes | (ok ? b->gap_causes : 0);
    h->rows_lost_before = s->rows_lost_pending;

    h->has_prev_seg_seq = ok && prev_seq != 0;
    h->prev_seg_seq = prev_seq;

    bool new_session = ok && b->rec_session != s->rec_session;
    h->has_prev_rec_session = new_session && prev_seq != 0;
    h->prev_rec_session = ok ? b->rec_session : 0;

    h->has_prev_fin_err = ok && prev_seq != 0 && b->fin_state != WF6_FIN_OPEN;
    h->prev_fin_err = !ok ? 0 : (b->fin_state == WF6_FIN_NOT ? 0x40u : b->fin_err);

    h->has_prev_session_rows_lost = new_session && (b->have_prev_lost != 0);
    h->prev_session_rows_lost = ok ? b->prev_session_rows_lost : 0;

    h->has_cleared = ok && (b->have_cleared != 0);
    h->cleared_seq_min = ok ? b->cleared_min : 0;
    h->cleared_seq_max = ok ? b->cleared_max : 0;
}

/* NVS commit: old u32 key "seg_seq" + blob in ONE commit */
typedef struct {
    void (*set_u32)(void *ctx, const char *key, uint32_t v);
    void (*set_blob)(void *ctx, const char *key, const void *data, size_t len);
    void (*commit)(void *ctx);
} wf6_nvs_ops_t;

static inline void wf6_nvs_commit(const wf6_nvs_ops_t *o, void *ctx, const wf6_blob_t *b)
{
    o->set_u32(ctx, "seg_seq", b->seg_seq);
    o->set_blob(ctx, "wf_seg", b, sizeof(*b));
    o->commit(ctx);
}

/* ================================================================
 * 4. boot reconcile
 * ================================================================ */

#define WF6_CLEAN_NULL  0u  /* pre-v6 file: unknown */
#define WF6_CLEAN_TRUE  1u
#define WF6_CLEAN_FALSE 2u

static inline uint8_t wf6_clean(uint32_t stride, long payload, const uint8_t *last64)
{
    /* payload = file size - payload offset; last64 = last 64 bytes or NULL */
    if (stride != ASWF6_ROW_STRIDE) return WF6_CLEAN_NULL;
    if (payload < 64 || payload % (long)stride != 64 || last64 == NULL) return WF6_CLEAN_FALSE;
    aswf6_trailer_t t;
    if (!aswf6_trailer_parse(last64, &t)) return WF6_CLEAN_FALSE;
    if (t.rows != (uint32_t)(payload / (long)stride)) return WF6_CLEAN_FALSE;
    return WF6_CLEAN_TRUE;
}

/* ================================================================
 * 5. export: rows evicted from ring while file is being sent
 * ================================================================ */

typedef struct { bool gap; uint32_t lost_in; } wf6_export_t;

/* Ring slot of the row with global index g; false: evicted or not yet written. */
static inline bool wf6_ring_slot(uint32_t g, uint32_t total, uint32_t count,
                                 uint32_t cap, uint32_t head, uint32_t *slot)
{
    if (cap == 0u || g >= total || total - g > count) return false;
    *slot = (head + cap - (total - g) % cap) % cap;
    return true;
}

/* Stride from the first 319 header bytes (same acceptance rule as v5 firmware). */
static inline uint32_t wf6_parse_stride(const char *hdr, uint32_t row_bytes)
{
    const char *p = strstr(hdr, "\"row_stride\":");
    if (!p) return row_bytes;
    unsigned long v = 0;
    for (p += 13; *p >= '0' && *p <= '9'; p++) v = v * 10 + (unsigned long)(*p - '0');
    return (v >= row_bytes && v <= (unsigned long)row_bytes + 128) ? (uint32_t)v : row_bytes;
}

static inline bool wf6_export_step(wf6_export_t *e, bool row_copied, uint16_t *flags)
{
    if (!row_copied) {
        e->gap = true;
        e->lost_in++;
        return false;
    }
    if (e->gap) {
        *flags |= (uint16_t)(ASWF6_F_GAP_BEFORE | ASWF6_F_GAP_RING);
        e->gap = false;
    }
    return true;
}
