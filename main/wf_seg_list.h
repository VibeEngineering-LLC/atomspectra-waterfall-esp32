#pragma once
/* 1.2.45: one JSON object of GET /api/waterfall/segments (shared by web_waterfall.c and the host tests).
 * Fields up to "format" are unchanged since 1.2.42; session..step are new (wf_seg_info.h);
 * record_id is the header's 32-hex string, null for format 6 and unreadable headers (wf_seg_rid.h). */
#include <stdio.h>
#include <stdbool.h>
#include <inttypes.h>
#include "spectrogram.h"
#include "wf_seg_rid.h"

#define WF_SEG_LIST_LINE 384   /* longest line with record_id: 345 B (all fields at their maximum) */

static inline int wf_seg_list_line(char *line, size_t cap, const wf_seg_reg_t *r, bool first)
{
    char seq_s[16], sat_s[24], fe_s[8], rid_s[36];
    wf_seg_rid_json(rid_s, sizeof rid_s, (r->format == 7 || r->format == 8) && r->rid_ok, r->record_id);
    if (r->seg_seq) snprintf(seq_s, sizeof(seq_s), "%" PRIu32, r->seg_seq);
    else            snprintf(seq_s, sizeof(seq_s), "null");
    if (r->started_at) snprintf(sat_s, sizeof(sat_s), "%lld", (long long)r->started_at);
    else               snprintf(sat_s, sizeof(sat_s), "null");
    const char *clean_s = r->clean == 1 ? "true" : r->clean == 2 ? "false" : "null";
    if (r->clean) snprintf(fe_s, sizeof(fe_s), "%u", (unsigned)r->fin_err);
    else          snprintf(fe_s, sizeof(fe_s), "null");
    int n = snprintf(line, cap,
                     "%s{\"name\":\"seg_%05" PRIu32 ".aswf\",\"idx\":%" PRIu32 ","
                     "\"bytes\":%ld,\"rows\":%ld,\"finalized\":%s,"
                     "\"seg_seq\":%s,\"started_at\":%s,\"clean\":%s,\"fin_err\":%s,\"format\":%u,"
                     "\"session\":%" PRIu32 ",\"first_seq\":%" PRIu32 ",\"t_first\":%" PRIu32
                     ",\"t_last\":%" PRIu32 ",\"step\":%" PRIu32 ",\"record_id\":%s}",
                     first ? "" : ",", r->idx, r->idx, (long)r->bytes, (long)r->rows,
                     r->finalized ? "true" : "false", seq_s, sat_s, clean_s, fe_s,
                     (r->format == 7 || r->format == 8) ? (unsigned)r->format : 6u,
                     r->session, r->first_seq, r->t_first, r->t_last, r->step, rid_s);
    /* snprintf returns the WANTED length: refuse truncation instead of sending past the buffer */
    if (n < 0 || (size_t)n >= cap) return -1;
    return n;
}
