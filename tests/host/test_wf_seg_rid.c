/* test_wf_seg_rid.c - host test of wf_seg_rid.h and of the record_id field of GET /api/waterfall/segments
 * (wf_seg_list.h) and of wf_seg_rebuild_entry (1.2.45). The header is built exactly as the firmware
 * builds it: 32-byte ASWF 7 prefix + wf_v7_seg_json. Exit 0 = all passed. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "spectrogram.h"
#include "wf_v7_meta.h"
#include "wf_seg_rid.h"
#include "wf_seg_list.h"
#include "wf_seg_rebuild_range.h"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static const uint8_t ID[16] = {0x66, 0x47, 0x5c, 0x24, 0x57, 0x6b, 0x80, 0x9e,
                               0x01, 0x24, 0x8f, 0xbb, 0x36, 0x03, 0x4a, 0xf0};

/* prefix + JSON as aswf7_create writes them; returns the file length */
static size_t make_header(uint8_t *b, size_t cap, const uint8_t id[16])
{
    static const double cal[3] = {3.65433919686524, 0.410925651361521, 4.48813599969944e-05};
    char json[512];
    size_t jl = wf_v7_seg_json(json, sizeof json, id, cal, 3, "TEST-0001");
    if (!jl || 32u + jl > cap) return 0;
    memset(b, 0, 32);
    memcpy(b, "ASW7", 4);
    b[4] = 7; b[6] = 4;
    b[8] = (uint8_t)jl; b[9] = (uint8_t)(jl >> 8); b[10] = (uint8_t)(jl >> 16); b[11] = (uint8_t)(jl >> 24);
    b[13] = 0x20;   /* 8192 channels */
    b[16] = 31;     /* mask APPEND */
    memcpy(b + 32, json, jl);
    return 32u + jl;
}

static void list_line(const wf_seg_reg_t *r, char *out, size_t cap)
{
    int n = wf_seg_list_line(out, cap, r, true);
    CHECK(n > 0);
    if (n <= 0) out[0] = '\0';
}

int main(void)
{
    uint8_t b[1024], got[16];
    size_t n = make_header(b, sizeof b, ID);
    CHECK(n > 80u);

    /* a: the firmware header -> the same 16 bytes; a probe of WF_SEG_RID_PROBE bytes is enough */
    memset(got, 0, sizeof got);
    CHECK(wf_seg_rid_parse(b, n < WF_SEG_RID_PROBE ? n : WF_SEG_RID_PROBE, got));
    CHECK(memcmp(got, ID, 16) == 0);

    /* b: not ASWF 7 (format 6 signature "ASWF") -> no id */
    uint8_t v6[256];
    memcpy(v6, b, sizeof v6);
    memcpy(v6, "ASWF", 4);
    CHECK(!wf_seg_rid_parse(v6, sizeof v6, got));

    /* c: torn header: the id cut in the middle, or the JSON length shorter than the id */
    CHECK(!wf_seg_rid_parse(b, 32u + 48u + 20u, got));
    uint8_t sh[256];
    memcpy(sh, b, sizeof sh);
    sh[8] = 60; sh[9] = 0; sh[10] = 0; sh[11] = 0;
    CHECK(!wf_seg_rid_parse(sh, sizeof sh, got));

    /* d: a damaged hex digit -> no id (never a half-parsed value) */
    uint8_t bad[256];
    memcpy(bad, b, sizeof bad);
    char *p = strstr((char *)bad + 32, "\"record_id\":\"");
    CHECK(p != NULL);
    if (p) p[13 + 5] = 'x';
    CHECK(!wf_seg_rid_parse(bad, sizeof bad, got));

    /* e: list line: v7 with id -> the header string; v7 unreadable -> null; format 6 -> null */
    wf_seg_reg_t r;
    memset(&r, 0, sizeof r);
    r.idx = 3305; r.seg_seq = 3305; r.started_at = 1797450393; r.rows = 11; r.bytes = 181262;
    r.finalized = true; r.valid = true; r.format = 7; r.clean = 1;
    r.rid_ok = 1; memcpy(r.record_id, ID, 16);
    char line[WF_SEG_LIST_LINE];
    list_line(&r, line, sizeof line);
    CHECK(strstr(line, "\"record_id\":\"66475c24576b809e01248fbb36034af0\"}") != NULL);
    char hdr_id[64];
    snprintf(hdr_id, sizeof hdr_id, "\"record_id\":\"%.32s\"", strstr((char *)b + 32, "\"record_id\":\"") + 13);
    CHECK(strstr(line, hdr_id) != NULL);   /* same text as in the header */
    r.rid_ok = 0;
    list_line(&r, line, sizeof line);
    CHECK(strstr(line, "\"record_id\":null}") != NULL);
    r.rid_ok = 1; r.format = 6;
    list_line(&r, line, sizeof line);
    CHECK(strstr(line, "\"record_id\":null}") != NULL);

    /* f: the longest line still fits WF_SEG_LIST_LINE */
    memset(&r, 0xFF, sizeof r);
    r.format = 7; r.rid_ok = 1; r.clean = 1; r.finalized = true; r.valid = true;
    r.started_at = INT64_MAX; r.bytes = 0x7FFFFFFF; r.rows = 0x7FFFFFFF;
    CHECK(wf_seg_list_line(line, sizeof line, &r, false) > 0);

    /* g: rebuild of a reused slot drops the previous segment's id; the caller sets it from the file */
    wf_seg_reg_t e;
    memset(&e, 0, sizeof e);
    e.rid_ok = 1; memcpy(e.record_id, ID, 16);
    wf_seg_rebuild_entry(&e, 77, 77, 0, 10, 4096, 0, NULL, 0);
    CHECK(e.rid_ok == 0);
    uint8_t zero[16] = {0};
    CHECK(memcmp(e.record_id, zero, 16) == 0);

    if (g_fail) { printf("test_wf_seg_rid: %d FAILED\n", g_fail); return 1; }
    printf("test_wf_seg_rid: all passed\n");
    return 0;
}
