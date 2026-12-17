/* test_wf_seg_info.c - host test of wf_seg_info.h (1.2.45: audit F1, F8; second pass F-A) and of the
 * record fields of wf_seg_rebuild_entry (audit F2). Exit 0 = all passed. */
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

/* one segment: row lengths len[0..n-1], seq from seq0 (seq0 == 0: the first row starts a session) */
static wf_seg_info_t feed(const uint32_t *len, uint32_t n, uint32_t seq0)
{
    wf_seg_info_t i;
    wf_seg_info_reset(&i);
    uint32_t t = 1797490000;
    for (uint32_t k = 0; k < n; k++) {
        t += len[k];
        wf_seg_info_row(&i, T(t), D(len[k]), 77, seq0 + k);
    }
    return i;
}

/* second pass F-A: the writer (rows one by one, open step published, the finished segment published
 * from its rows) and the rebuild after a reboot (scan of the same rows, wf_seg_rebuild_entry, then the
 * scan info) give the same step */
static void same_after_reboot(const char *name, const uint32_t *len, uint32_t n, uint32_t seq0, uint32_t want)
{
    wf_seg_info_t w;
    wf_seg_info_reset(&w);
    uint32_t t = 1797490000, open_step = 0;
    for (uint32_t k = 0; k < n; k++) {
        t += len[k];
        wf_seg_info_row(&w, T(t), D(len[k]), 77, seq0 + k);
        open_step = wf_seg_info_open_step(&w, 5);
    }
    wf_seg_info_t s = feed(len, n, seq0);
    wf_seg_reg_t e;
    memset(&e, 0, sizeof e);
    e.step = 9999;
    wf_seg_rebuild_entry(&e, 77, 77, 0, n, 4096, 0, NULL, 0);
    e.step = s.step;   /* reg_set_info after the rebuild copies the scan info */
    printf("%s: finished %u, after reboot %u (open %u)\n", name, (unsigned)w.step, (unsigned)e.step, (unsigned)open_step);
    CHECK(w.step == want && e.step == want);
}

int main(void)
{
    static const uint32_t firsts[3] = {78, 11, 0};
    for (int f = 0; f < 3; f++) {
        uint32_t a[31];
        a[0] = firsts[f];
        for (int k = 1; k < 31; k++) a[k] = 5;
        wf_seg_info_t one = feed(a, 1, 0);
        CHECK(one.step == firsts[f] && wf_seg_info_open_step(&one, 5) == 5);   /* open segment: the interval */
        wf_seg_info_t two = feed(a, 2, 0);
        CHECK(two.step == 5 && wf_seg_info_open_step(&two, 5) == 5);
        wf_seg_info_t all = feed(a, 31, 0);
        CHECK(all.step == 5 && all.firm && all.rows == 31);
    }
    static const uint32_t jit[6] = {5, 6, 5, 6, 5, 6}, tail[5] = {5, 6, 5, 6, 2}, shortseg[2] = {78, 6};
    static const uint32_t steady[5] = {600, 600, 599, 600, 600}, reset[4] = {5, 5, 5, 3600};
    same_after_reboot("jitter 5/6", jit, 6, 1, 5);
    same_after_reboot("jitter and a short last row", tail, 5, 1, 5);
    same_after_reboot("short segment (session start and 1 row)", shortseg, 2, 0, 6);
    same_after_reboot("one 599 among 600", steady, 5, 1, 600);
    same_after_reboot("reset row after a confirmed step", reset, 4, 1, 5);

    /* audit F8: the clock steps back: t_last stays the latest end */
    wf_seg_info_t j;
    wf_seg_info_reset(&j);
    for (uint32_t k = 0; k < 5; k++)
        wf_seg_info_row(&j, T(1797450000 + 600 * k), D(steady[k]), 9, k + 1);
    wf_seg_info_row(&j, T(1797440000), D(600), 9, 6);
    CHECK(j.t_last == 1797450000 + 600 * 4 && j.t_first == 1797450000 && j.step == 600);
    /* rows without time first: t_first = first row with time */
    wf_seg_info_t n;
    wf_seg_info_reset(&n);
    wf_seg_info_row(&n, INT64_MIN, D(5), 3, 0);
    wf_seg_info_row(&n, T(1797490005), D(5), 3, 1);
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
