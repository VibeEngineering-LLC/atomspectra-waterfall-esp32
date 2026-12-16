#include "wf_v7_store.h"
#include "wf_v7_read.h"
#include "wf_v7_meta.h"
#include "aswf7_resume.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #e); exit(1); } } while (0)
#define CH 8192u
#define SESSION 42u
#define SEQ0 1000u

static int sync_cb(FILE *f, void *c) { (void)c; return fflush(f) || fsync(fileno(f)) ? -1 : 0; }
static int trunc_cb(FILE *f, uint64_t len, void *c) { (void)c; return fflush(f) || ftruncate(fileno(f), (off_t)len) ? -1 : 0; }

static const uint8_t ID[16] = {0x51, 0xa7, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0xfe};
static const double CAL[5] = {0.1, 2.9876543210987654, -3.3e-07, 1.0000000000000002e-10, -0.0};
static const char SERIAL[] = "AS-12\"\\\x01\xd0\x96";

static char JSON[768];
static size_t JSON_LEN;

static void fill(uint16_t *counts, uint32_t seq) {
    for (uint32_t c = 0; c < CH; c++)
        counts[c] = (uint16_t)((c * 7u + seq) & 0xFFFFu);
}

static void put_row(aswf7_writer *w, uint32_t seq) {
    static uint16_t counts[CH];
    static uint8_t payload[2 * CH];
    static uint8_t *work = NULL;
    if (!work) {
        work = (uint8_t *)malloc(WF_V7_WORK_BYTES);
        CHECK(work);
    }
    fill(counts, seq);
    for (uint32_t c = 0; c < CH; c++) {
        payload[2 * c]     = (uint8_t)(counts[c] & 0xFFu);
        payload[2 * c + 1] = (uint8_t)((counts[c] >> 8) & 0xFFu);
    }
    aswf7_row row;
    row.t           = 100000000 + (int64_t)seq * 50000000;
    row.d_us        = 5000000;
    row.session     = SESSION;
    row.seq         = seq;
    row.code        = 2;
    row.payload     = payload;
    row.payload_len = 2 * CH;
    CHECK(wf_v7_append_sync(w, &row, work, WF_V7_WORK_BYTES) == ASWF7_OK);
}

static void write_new(const char *path, uint32_t rows, int native, int close_it) {
    remove(path);
    FILE *f = fopen(path, "w+b");
    CHECK(f);
    aswf7_writer w = {0};
    int rc;
    if (native)
        rc = aswf7_create_native(&w, f, CH, ASWF7_MASK_APPEND, ID, sync_cb, NULL);
    else
        rc = aswf7_create(&w, f, (const uint8_t *)JSON, (uint32_t)JSON_LEN, CH, ASWF7_MASK_APPEND, sync_cb, NULL);
    if (rc != ASWF7_OK)
        fclose(f);
    CHECK(rc == ASWF7_OK);
    for (uint32_t i = 0; i < rows; i++)
        put_row(&w, SEQ0 + i);
    if (close_it)
        CHECK(aswf7_close(&w) == ASWF7_OK);
    else
        aswf7_abort(&w);
}

static uint32_t read_count(const char *path, int *completed, int expect_rc_end) {
    static uint16_t buf[CH];
    static uint16_t expected[CH];
    FILE *f = fopen(path, "rb");
    CHECK(f);
    wf_v7_cursor_t cur;
    wf_v7_record_t rec;
    CHECK(wf_v7_read_open(f, &cur));
    int rc;
    uint32_t k = 0;
    while ((rc = wf_v7_read_next(f, &cur, buf, CH, &rec)) == 1) {
        fill(expected, SEQ0 + k);
        CHECK(memcmp(buf, expected, sizeof expected) == 0);
        CHECK(rec.session == SESSION);
        CHECK(rec.seq == SEQ0 + k);
        CHECK(rec.duration_us == 5000000);
        k++;
    }
    CHECK(rc == expect_rc_end);
    *completed = cur.completed;
    fclose(f);
    return cur.rows;
}

static uint64_t file_size(const char *path) {
    FILE *f = fopen(path, "rb");
    CHECK(f);
    CHECK(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    CHECK(sz >= 0);
    fclose(f);
    return (uint64_t)sz;
}

static void json_in_file(const char *path, const char *json, size_t len) {
    FILE *f = fopen(path, "rb");
    CHECK(f);
    uint8_t prefix[32];
    CHECK(fread(prefix, 1, 32, f) == 32);
    uint32_t j = aswf7_get_u32(prefix + 8);
    CHECK(j == (uint32_t)len);
    uint8_t *buf = (uint8_t *)malloc(j);
    CHECK(buf);
    CHECK(fread(buf, 1, j, f) == j);
    CHECK(memcmp(buf, json, j) == 0);
    free(buf);
    fclose(f);
}

static void strict_open(const char *path, uint64_t expect_rows) {
    FILE *f = fopen(path, "r+b");
    CHECK(f);
    aswf7_resume_state *h = (aswf7_resume_state *)malloc(sizeof *h);
    aswf7_scan_buffer *s  = (aswf7_scan_buffer *)malloc(sizeof *s);
    CHECK(h);
    CHECK(s);
    aswf7_writer w = {0};
    CHECK(aswf7_resume(&w, f, h, s, sync_cb, NULL) == ASWF7_OK);
    CHECK(w.count == expect_rows);
    aswf7_abort(&w);
    free(h);
    free(s);
}

int main(void) {
    JSON_LEN = wf_v7_seg_json(JSON, sizeof JSON, ID, CAL, 5, SERIAL);
    CHECK(JSON_LEN > 0);

    /* 1. json_unit */
    {
        char a[768];
        size_t n = wf_v7_seg_json(a, sizeof a, ID, NULL, 0, NULL);
        CHECK(n > 0);
        write_new("meta-native.aswf", 1, 1, 1);
        json_in_file("meta-native.aswf", a, n);

        CHECK(strstr(JSON, "\"serial\":\"AS-12\\\"\\\\\\u0001\xd0\x96\"") != NULL);
        CHECK(strstr(JSON, "\"calibration\":[0.10000000000000001,2.9876543210987654,-3.3000000000000002e-07,1.0000000000000002e-10,0]") != NULL);

        {
            char bad[256];
            size_t bn = wf_v7_seg_json(bad, sizeof bad, ID, NULL, 0, "\xc0\x80");
            CHECK(bn > 0);
            CHECK(strstr(bad, "\"serial\"") == NULL);
        }
        {
            char nb[256];
            const double nancal[2] = {1.0, NAN};
            size_t nn = wf_v7_seg_json(nb, sizeof nb, ID, nancal, 2, NULL);
            CHECK(nn > 0);
            CHECK(strstr(nb, "\"calibration\"") == NULL);
        }
        {
            char tiny[20];
            size_t tn = wf_v7_seg_json(tiny, 20, ID, CAL, 5, SERIAL);
            CHECK(tn == 0);
        }
        printf("PASS json_unit\n");
    }

    /* 2. closed */
    {
        write_new("meta-closed.aswf", 300, 0, 1);
        json_in_file("meta-closed.aswf", JSON, JSON_LEN);
        int done = 0;
        CHECK(read_count("meta-closed.aswf", &done, 0) == 300 && done);
        strict_open("meta-closed.aswf", 300);
        printf("PASS closed\n");
    }

    /* 3. torn */
    {
        write_new("meta-torn.aswf", 300, 0, 0);
        uint64_t sz = file_size("meta-torn.aswf");
        CHECK(truncate("meta-torn.aswf", (off_t)(sz - 100)) == 0);
        int done = 0;
        CHECK(read_count("meta-torn.aswf", &done, 0) == 299 && !done);

        FILE *f = fopen("meta-torn.aswf", "r+b");
        CHECK(f);
        aswf7_resume_state *h = (aswf7_resume_state *)malloc(sizeof *h);
        aswf7_scan_buffer *s  = (aswf7_scan_buffer *)malloc(sizeof *s);
        CHECK(h);
        CHECK(s);
        aswf7_writer w = {0};
        CHECK(aswf7_recover(&w, f, h, s, sync_cb, trunc_cb, NULL) == ASWF7_OK);
        CHECK(w.count == 299);
        CHECK(w.tail_bytes > 0);
        CHECK(w.session == SESSION);
        CHECK(w.last_seq == SEQ0 + 298);
        for (uint32_t i = 0; i < 20; i++)
            put_row(&w, SEQ0 + 299 + i);
        CHECK(aswf7_close(&w) == ASWF7_OK);
        free(h);
        free(s);

        int done2 = 0;
        CHECK(read_count("meta-torn.aswf", &done2, 0) == 319 && done2);
        json_in_file("meta-torn.aswf", JSON, JSON_LEN);
        strict_open("meta-torn.aswf", 319);
        printf("PASS torn\n");
    }

    /* 4. resumed */
    {
        write_new("meta-resumed.aswf", 300, 0, 1);
        FILE *f = fopen("meta-resumed.aswf", "r+b");
        CHECK(f);
        aswf7_resume_state *h = (aswf7_resume_state *)malloc(sizeof *h);
        aswf7_scan_buffer *s  = (aswf7_scan_buffer *)malloc(sizeof *s);
        CHECK(h);
        CHECK(s);
        aswf7_writer w = {0};
        CHECK(aswf7_resume(&w, f, h, s, sync_cb, NULL) == ASWF7_OK);
        CHECK(w.count == 300);
        for (uint32_t i = 0; i < 10; i++)
            put_row(&w, SEQ0 + 300 + i);
        CHECK(aswf7_close(&w) == ASWF7_OK);
        free(h);
        free(s);
        strict_open("meta-resumed.aswf", 310);
        json_in_file("meta-resumed.aswf", JSON, JSON_LEN);
        printf("PASS resumed\n");
    }

    /* 5. legacy */
    {
        write_new("meta-legacy.aswf", 260, 1, 1);
        int done = 0;
        CHECK(read_count("meta-legacy.aswf", &done, 0) == 260 && done);
        strict_open("meta-legacy.aswf", 260);
        printf("PASS legacy\n");
    }

    /* 6. old_torn */
    {
        write_new("meta-legacy-torn.aswf", 258, 1, 0);
        uint64_t sz = file_size("meta-legacy-torn.aswf");
        CHECK(truncate("meta-legacy-torn.aswf", (off_t)(sz - 100)) == 0);
        int done = 0;
        CHECK(read_count("meta-legacy-torn.aswf", &done, 0) == 257 && !done);
        printf("PASS old_torn\n");
    }

    printf("ALL PASS\n");
    return 0;
}
