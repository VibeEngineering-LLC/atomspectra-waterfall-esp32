#pragma once
#include "aswf_v6.h"

typedef struct {
    bool        is_segment;
    uint32_t    seg_seq, total_at_open, interval_sec;
    long        started_at;
    bool        has_temp;
    double      temp_at_open;
    bool        calib_changed;
    const char *serial;
    const double *calibration;
    int         calib_n;
    uint32_t    rec_session;
    uint32_t    row_seq_first;
    bool        has_prev_rec_session;
    uint32_t    prev_rec_session;
    bool        has_prev_seg_seq;
    uint32_t    prev_seg_seq;
    bool        has_prev_fin_err;
    uint32_t    prev_fin_err;
    uint32_t    gap_causes, rows_lost_before;
    bool        has_prev_session_rows_lost;
    uint32_t    prev_session_rows_lost;
    bool        has_cleared;
    uint32_t    cleared_seq_min, cleared_seq_max;
    uint32_t    baseline_crc32;
} aswf6_hdr_t;

static inline bool aswf6_app(char *buf, size_t cap, size_t *n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf + *n, cap - *n, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= cap - *n)
        return false;
    *n += (size_t)r;
    return true;
}

static inline bool aswf6_hdr_build(char buf[ASWF6_HDR_RESERVE],
                                   const aswf6_hdr_t *h,
                                   uint32_t *hdr_crc_out)
{
    size_t n = 0;
    size_t cap = ASWF6_HDR_RESERVE;

    if (!aswf6_app(buf, cap, &n,
                   "{\"saved_rows\":%10u,\"saved_at\":%10u", 0u, 0u))
        return false;

    if (!aswf6_app(buf, cap, &n,
                   ",\"format\":\"atomspectra-waterfall\","
                   "\"version\":6,"
                   "\"channels\":8192,"
                   "\"dtype\":\"uint16\","
                   "\"byte_order\":\"little\","
                   "\"row_stride\":16426"))
        return false;

    if (!aswf6_app(buf, cap, &n, ",\"row_fields\":" "%s", ASWF6_ROW_FIELDS))
        return false;

    if (h->is_segment) {
        if (!aswf6_app(buf, cap, &n,
                       ",\"baseline\":{\"dtype\":\"uint32\","
                       "\"channels\":8192,"
                       "\"byte_order\":\"little\"}"))
            return false;
    }

    if (!aswf6_app(buf, cap, &n, ",\"compressed\":false"))
        return false;

    if (h->is_segment) {
        if (!aswf6_app(buf, cap, &n, ",\"seg_seq\":" "%" PRIu32, h->seg_seq))
            return false;
    }

    if (h->is_segment && !aswf6_app(buf, cap, &n, ",\"total_at_open\":" "%" PRIu32, h->total_at_open))
        return false;   /* у export накопленного счёта нет */
    if (!aswf6_app(buf, cap, &n,
                   ",\"interval_sec\":" "%" PRIu32
                   ",\"started_at\":%ld",
                   h->interval_sec, h->started_at))
        return false;

    if (h->has_temp) {
        if (!aswf6_app(buf, cap, &n, ",\"temp_at_open\":%.2f", h->temp_at_open))
            return false;
    }

    if (h->calib_changed) {
        if (!aswf6_app(buf, cap, &n, ",\"calib_changed\":true"))
            return false;
    }

    if (h->serial && h->serial[0]) {
        if (!aswf6_app(buf, cap, &n, ",\"serial\":\"%s\"", h->serial))
            return false;
    }

    if (h->calib_n > 0) {
        if (!aswf6_app(buf, cap, &n, ",\"calibration\":["))
            return false;
        for (int i = 0; i < h->calib_n; i++) {
            if (i > 0) {
                if (!aswf6_app(buf, cap, &n, ","))
                    return false;
            }
            if (!aswf6_app(buf, cap, &n, "%.15g", h->calibration[i]))
                return false;
        }
        if (!aswf6_app(buf, cap, &n, "]"))
            return false;
    }

    if (h->is_segment) {
        if (!aswf6_app(buf, cap, &n, ",\"kind\":\"segment\""))
            return false;
    } else {
        if (!aswf6_app(buf, cap, &n, ",\"kind\":\"export\""))
            return false;
    }

    if (!aswf6_app(buf, cap, &n, ",\"rec_session\":" "%" PRIu32, h->rec_session))
        return false;

    if (h->is_segment) {
        if (!aswf6_app(buf, cap, &n, ",\"row_seq_first\":" "%" PRIu32, h->row_seq_first))
            return false;
    }

    if (h->is_segment && h->has_prev_rec_session) {
        if (!aswf6_app(buf, cap, &n,
                       ",\"prev_rec_session\":" "%" PRIu32, h->prev_rec_session))
            return false;
    }

    if (h->is_segment && h->has_prev_seg_seq) {
        if (!aswf6_app(buf, cap, &n, ",\"prev_seg_seq\":" "%" PRIu32, h->prev_seg_seq))
            return false;
    }

    if (h->is_segment && h->has_prev_fin_err) {
        if (!aswf6_app(buf, cap, &n, ",\"prev_fin_err\":" "%" PRIu32, h->prev_fin_err))
            return false;
    }

    if (h->is_segment) {
        if (!aswf6_app(buf, cap, &n,
                       ",\"gap_causes\":" "%" PRIu32
                       ",\"rows_lost_before\":" "%" PRIu32,
                       h->gap_causes, h->rows_lost_before))
            return false;
    }

    if (h->is_segment && h->has_prev_session_rows_lost) {
        if (!aswf6_app(buf, cap, &n,
                       ",\"prev_session_rows_lost\":" "%" PRIu32,
                       h->prev_session_rows_lost))
            return false;
    }

    if (h->is_segment && h->has_cleared) {
        if (!aswf6_app(buf, cap, &n,
                       ",\"cleared_seq_min\":" "%" PRIu32
                       ",\"cleared_seq_max\":" "%" PRIu32,
                       h->cleared_seq_min, h->cleared_seq_max))
            return false;
    }

    if (!aswf6_app(buf, cap, &n, ",\"sat_policy\":\"clip\""))
        return false;

    if (h->is_segment) {
        if (!aswf6_app(buf, cap, &n, ",\"baseline_crc32\":" "%" PRIu32, h->baseline_crc32))
            return false;
    }

    {
        size_t pos = n;
        uint8_t pre[8] = {'A', 'S', 'W', 'F'};
        aswf6_put32(pre + 4, ASWF6_HDR_RESERVE);
        uint32_t c = aswf6_crc32_upd(0xFFFFFFFFu, pre, 8);
        c = aswf6_crc32_upd(c, (const uint8_t *)buf, pos);
        c ^= 0xFFFFFFFFu;

        if (!aswf6_app(buf, cap, &n, ",\"hdr_crc32\":" "%" PRIu32 "}", c))
            return false;

        if (hdr_crc_out)
            *hdr_crc_out = c;
    }

    for (size_t i = n; i < cap; i++)
        buf[i] = ' ';

    return true;
}
