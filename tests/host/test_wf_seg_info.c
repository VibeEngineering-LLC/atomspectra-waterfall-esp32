/* test_wf_seg_info.c - host test of wf_seg_info.h (1.2.45, audit F1, F8) and of the record fields
 * of wf_seg_rebuild_entry (audit F2). Exit 0 = all passed. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "spectrogram.h"
#include "wf_seg_info.h"
#include "wf_seg_rebuild_range.h"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)
#define T(s) ((int64_t)(s) * INT64_C(10000000))
#define D(s) ((uint64_t)(s) * UINT64_C(1000000))

/* rows of one segment: first row of a session (seq 0) of length first, then n rows of 5 s */
static wf_seg_info_t seg(uint32_t first, uint32_t n, uint32_t hint)
{
    wf_seg_info_t i;
    wf_seg_info_reset(&i);
    uint32_t t = 1797490000;
    wf_seg_info_row(&i, T(t), D(first), 77, 0, hint);
    for (uint32_t k = 1; k <= n; k++)
        wf_seg_info_row(&i, T(t + 5 * k), D(5), 77, k, hint);
    return i;
}

int main(void)
{
    static const uint32_t firsts[3] = {78, 11, 0};
    for (int f = 0; f < 3; f++) {
        wf_seg_info_t a = seg(firsts[f], 0, 5);
        CHECK(a.step == 5);                    /* writer: one row, the interval is the step */
        wf_seg_info_t b = seg(firsts[f], 1, 0);
        CHECK(b.step == 5);                    /* boot scan: one 5 s row after the first row */
        wf_seg_info_t c = seg(firsts[f], 30, 0);
        CHECK(c.step == 5 && c.firm && c.rows == 31);
        wf_seg_info_t d = seg(firsts[f], 30, 5);
        CHECK(d.step == 5 && d.firm);
    }
    /* a reset row (long length, seq != 0) after the step is confirmed does not change it */
    wf_seg_info_t r = seg(78, 10, 0);
    wf_seg_info_row(&r, T(1797490100), D(3600), 77, 11, 0);
    CHECK(r.step == 5);
    /* one 599 s row among 600 s rows: the step stays 600 */
    wf_seg_info_t j;
    wf_seg_info_reset(&j);
    static const uint32_t lens[5] = {600, 600, 599, 600, 600};
    for (uint32_t k = 0; k < 5; k++)
        wf_seg_info_row(&j, T(1797450000 + 600 * k), D(lens[k]), 9, k + 1, 0);
    CHECK(j.step == 600);
    /* audit F8: the clock steps back: t_last stays the latest end */
    wf_seg_info_row(&j, T(1797440000), D(600), 9, 6, 0);
    CHECK(j.t_last == 1797450000 + 600 * 4 && j.t_first == 1797450000);
    /* rows without time first: t_first = first row with time */
    wf_seg_info_t n;
    wf_seg_info_reset(&n);
    wf_seg_info_row(&n, INT64_MIN, D(5), 3, 0, 0);
    wf_seg_info_row(&n, T(1797490005), D(5), 3, 1, 0);
    CHECK(n.t_first == 1797490005 && n.t_last == 1797490005 && n.step == 5);

    /* audit F2: a registry slot reused by the rebuild carries no record info of its previous segment */
    wf_seg_reg_t e;
    memset(&e, 0, sizeof e);
    e.valid = true; e.idx = 12; e.session = 0xAAAA; e.first_seq = 9;
    e.t_first = 1700000000; e.t_last = 1700003600; e.step = 5;
    wf_seg_rebuild_entry(&e, 77, 77, 0, 10, 4096, 0, NULL, 0);
    CHECK(e.idx == 77 && e.session == 0 && e.first_seq == 0 && e.t_first == 0 && e.t_last == 0 && e.step == 0);

    if (g_fail) { printf("FAILED: %d\n", g_fail); return 1; }
    printf("PASS seg_info\n");
    return 0;
}
