#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include "wf_v7_read.h"

#define WF_HIST_MAX_FILES 256u
#define WF_HIST_WORK_N    (3u * WF_HIST_MAX_FILES)   /* ord + take + skip */

typedef struct {
    uint32_t idx;        /* segment index, file name seg_%05u.aswf */
    uint8_t  format;     /* 7/8 = native, others are skipped */
} wf_hist_seg_t;

typedef struct {
    const char *dir;
    uint32_t channels;
    uint32_t want;
    bool     skip_ring;
    uint32_t cur_session;
    uint32_t ring_first;
    uint16_t *buf;
    uint16_t *work;      /* WF_HIST_WORK_N entries, caller-owned (heap/PSRAM); NULL -> wf_hist_run returns 0 */
    bool (*pin)(void *ctx, uint32_t idx);
    void (*unpin)(void *ctx, uint32_t idx);
    bool (*emit)(void *ctx, const wf_v7_record_t *rec, const uint16_t *row);
    void *ctx;
} wf_hist_req_t;

static inline bool wf_hist_eligible(const wf_hist_req_t *q, const wf_v7_record_t *r)
{
    if (q->skip_ring && r->session == q->cur_session && r->seq >= q->ring_first)
        return false;
    return true;
}

static inline FILE *wf_hist_open(const wf_hist_req_t *q, uint32_t idx, wf_v7_cursor_t *c)
{
    char path[160];
    int n = snprintf(path, sizeof path, "%s/seg_%05" PRIu32 ".aswf", q->dir, idx);
    if (n < 0 || (size_t)n >= sizeof path)
        return NULL;
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (!wf_v7_read_open(f, c) || c->channels != q->channels) {
        fclose(f);
        return NULL;
    }
    return f;
}

static inline uint32_t wf_hist_count(const wf_hist_req_t *q, uint32_t idx)
{
    wf_v7_cursor_t c;
    FILE *f = wf_hist_open(q, idx, &c);
    if (!f)
        return 0;
    wf_v7_record_t r;
    uint32_t cnt = 0;
    while (wf_v7_read_next(f, &c, NULL, 0, &r) == 1) {
        if (wf_hist_eligible(q, &r))
            cnt++;
    }
    fclose(f);
    return cnt;
}

static inline uint32_t wf_hist_run(const wf_hist_req_t *q, const wf_hist_seg_t *segs,
                                   uint32_t n, uint32_t *planned)
{
    /* P2-5: ord/take/skip (3 x 512 B) live in the caller's q->work, not on the wf_dl stack. */
    if (q->work == NULL)
        return 0;
    uint16_t *ord = q->work, *take = ord + WF_HIST_MAX_FILES, *skip = take + WF_HIST_MAX_FILES;
    /* Step 1: build ord (indices into segs, format==7), insertion-sort by idx. */
    uint16_t ord_n = 0;
    for (uint32_t i = 0; i < n && ord_n < WF_HIST_MAX_FILES; i++) {
        if (segs[i].format == 7 || segs[i].format == 8)
            ord[ord_n++] = (uint16_t)i;
    }
    /* insertion sort ascending by segs[ord[k]].idx */
    for (uint16_t k = 1; k < ord_n; k++) {
        uint16_t tmp = ord[k];
        uint32_t key = segs[tmp].idx;
        uint16_t j = k;
        while (j > 0 && segs[ord[j - 1]].idx > key) {
            ord[j] = ord[j - 1];
            j--;
        }
        ord[j] = tmp;
    }

    /* Step 2: decide take/skip per file, newest first. */
    for (uint16_t k = 0; k < ord_n; k++) {
        take[k] = 0;
        skip[k] = 0;
    }
    uint32_t total = 0;
    for (int k = (int)ord_n - 1; k >= 0 && total < q->want; k--) {
        uint32_t idx = segs[ord[k]].idx;
        if (q->pin && !q->pin(q->ctx, idx))
            continue;
        uint32_t e = wf_hist_count(q, idx);
        if (q->unpin)
            q->unpin(q->ctx, idx);
        if (e > 65535u)
            e = 65535u;
        uint32_t t = e < (q->want - total) ? e : (q->want - total);
        take[k] = (uint16_t)t;
        skip[k] = (uint16_t)(e - t);
        total += t;
    }

    /* Step 3: report planned count. */
    if (planned)
        *planned = total;

    /* Step 4: emit rows in chronological (oldest-first) order. */
    uint32_t emitted = 0;
    for (uint16_t k = 0; k < ord_n; k++) {
        if (take[k] == 0)
            continue;
        uint32_t idx = segs[ord[k]].idx;
        if (q->pin && !q->pin(q->ctx, idx))
            continue;
        wf_v7_cursor_t c;
        FILE *f = wf_hist_open(q, idx, &c);
        if (!f) {
            if (q->unpin)
                q->unpin(q->ctx, idx);
            continue;
        }
        uint16_t j = 0, sent = 0;
        wf_v7_record_t r;
        bool ok = true;
        while (sent < take[k]) {
            int rc = wf_v7_read_next(f, &c, q->buf, q->channels, &r);
            if (rc != 1)
                break;
            if (!wf_hist_eligible(q, &r))
                continue;
            if (j < skip[k]) {
                j++;
                continue;
            }
            j++;
            if (!q->emit(q->ctx, &r, q->buf)) {
                ok = false;
                break;
            }
            sent++;
            emitted++;
        }
        fclose(f);
        if (q->unpin)
            q->unpin(q->ctx, idx);
        if (!ok)
            break;
    }

    /* Step 5. */
    return emitted;
}

/* 1.2.45: where the last wf_hist_seg walk stopped (audit F4). The page reads the open segment again
 * and again from the row it has; the reader checks every row it walks (CRC), so without this each
 * read walked the segment from its first row. Only the httpd task calls wf_hist_seg; the point is
 * used only for the same file (index and header CRC), at or before the asked row, inside the file. */
typedef struct {
    bool ok;
    uint32_t idx, hdr_crc, at;   /* at = rows before pos */
    long pos;
    wf_v7_cursor_t c;
    uint32_t walked;             /* rows walked by wf_hist_seg in total (host test) */
} wf_hist_resume_t;

static inline wf_hist_resume_t *wf_hist_resume(void)
{
    static wf_hist_resume_t r;
    return &r;
}

/* 1.2.45: rows skip, skip + every, skip + 2 * every, ... of ONE segment (at most q->want), oldest
 * first, every readable row (no ring filter): the page reads a whole record segment by segment,
 * at most 256 rows per request; every > 1 thins a long record (audit F5), 0 means 1.
 * A damaged suffix ends the segment (the reader stops). Returns the number of rows emitted. */
static inline uint32_t wf_hist_seg(const wf_hist_req_t *q, uint32_t idx, uint32_t skip, uint32_t every)
{
    if (every == 0)
        every = 1;
    if (q->pin && !q->pin(q->ctx, idx))
        return 0;
    wf_v7_cursor_t c;
    FILE *f = wf_hist_open(q, idx, &c);
    if (!f) {
        if (q->unpin)
            q->unpin(q->ctx, idx);
        return 0;
    }
    wf_hist_resume_t *rs = wf_hist_resume();
    uint32_t j = 0, sent = 0;
    if (rs->ok && rs->idx == idx && rs->hdr_crc == c.hdr_crc && rs->at <= skip &&
        rs->pos > 0 && (uint64_t)rs->pos <= c.size) {
        if (fseek(f, rs->pos, SEEK_SET) != 0) {
            rs->ok = false;
            fclose(f);
            if (q->unpin)
                q->unpin(q->ctx, idx);
            return 0;
        }
        uint64_t size = c.size;
        c = rs->c;
        c.size = size;
        j = rs->at;
    }
    wf_v7_record_t r;
    while (sent < q->want) {
        bool take = j >= skip && (j - skip) % every == 0;   /* other rows are walked without decoding the payload */
        if (wf_v7_read_next(f, &c, take ? q->buf : NULL, take ? q->channels : 0, &r) != 1)
            break;
        j++;
        rs->walked++;
        long p = ftell(f);
        rs->ok = p > 0;
        if (rs->ok) {
            rs->idx = idx;
            rs->hdr_crc = c.hdr_crc;
            rs->at = j;
            rs->pos = p;
            rs->c = c;
        }
        if (!take)
            continue;
        if (!q->emit(q->ctx, &r, q->buf))
            break;
        sent++;
    }
    fclose(f);
    if (q->unpin)
        q->unpin(q->ctx, idx);
    return sent;
}
