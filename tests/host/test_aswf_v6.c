#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "wf_v6_plan.h"

static int g_fail = 0;
#define CHECK(x) do { if (!(x)) { printf("FAIL %s %s:%d: %s\n", __func__, __FILE__, __LINE__, #x); g_fail++; } } while (0)

static int count_str(const char *hay, const char *n) {
    int c = 0;
    size_t nl = strlen(n);
    const char *p = hay;
    while ((p = strstr(p, n)) != NULL) { c++; p += nl; }
    return c;
}

static void make_hdr(aswf6_hdr_t *h) {
    memset(h, 0, sizeof(*h));
    static const double cal[3] = {1.5, 0.25, 1e-7};
    h->is_segment = true;
    h->seg_seq = 7;
    h->total_at_open = 0;
    h->interval_sec = 60;
    h->started_at = 1700000000;
    h->serial = "SN-TEST";
    h->calibration = cal;
    h->calib_n = 3;
    h->rec_session = 123;
    h->baseline_crc32 = 3735928559u;
}

static char g_nvs_log[256];
static void fake_set_u32(void *ctx, const char *key, uint32_t v) {
    (void)ctx;
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "u32:%s=%u;", key, (unsigned)v);
    memcpy(g_nvs_log + strlen(g_nvs_log), tmp, (size_t)n);
}
static void fake_set_blob(void *ctx, const char *key, const void *data, size_t len) {
    (void)ctx; (void)data;
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "blob:%s:%zu;", key, len);
    memcpy(g_nvs_log + strlen(g_nvs_log), tmp, (size_t)n);
}
static void fake_commit(void *ctx) {
    (void)ctx;
    memcpy(g_nvs_log + strlen(g_nvs_log), "commit;", 7);
}

static void test_row_layout(void) {
    static uint8_t spec[16384];
    for (int i = 0; i < 16384; i++) spec[i] = (uint8_t)(i * 7);

    aswf6_row_t r;
    memset(&r, 0, sizeof(r));
    r.duration = 0x1234;
    r.timestamp = 0x11223344;
    r.latitude = 1.0f;
    r.longitude = 2.0f;
    r.dose_rate = 3.0f;
    r.temperature = 4.0f;
    r.rec_session = 0xA1B2C3D4;
    r.row_seq = 0x01020304;
    r.row_flags = 0x8021;
    r.sat_ch = 0x0007;
    r.sat_lost = 0x00010002;

    uint8_t t[42];
    aswf6_row_tail(t, spec, &r);

    CHECK(ASWF6_ROW_STRIDE == 16426);
    CHECK(ASWF6_ROW_COVERS == 16422);
    CHECK(ASWF6_ROW_TAIL == 42);
    CHECK(ASWF6_SPECTRUM + ASWF6_ROW_TAIL == ASWF6_ROW_STRIDE);

    CHECK(aswf6_get16(t + 0) == 0x1234);
    CHECK(aswf6_get32(t + 2) == 0x11223344);
    {
        float v;
        v = 1.0f; CHECK(memcmp(t + 6, &v, 4) == 0);
        v = 2.0f; CHECK(memcmp(t + 10, &v, 4) == 0);
        v = 3.0f; CHECK(memcmp(t + 14, &v, 4) == 0);
        v = 4.0f; CHECK(memcmp(t + 18, &v, 4) == 0);
    }
    CHECK(aswf6_get32(t + 22) == 0xA1B2C3D4);
    CHECK(aswf6_get32(t + 26) == 0x01020304);
    CHECK(aswf6_get16(t + 30) == 0x8021);
    CHECK(aswf6_get16(t + 32) == 7);
    CHECK(aswf6_get32(t + 34) == 0x00010002);

    {
        static uint8_t crcbuf[16422];
        memcpy(crcbuf, spec, 16384);
        memcpy(crcbuf + 16384, t, 38);
        CHECK(aswf6_get32(t + 38) == aswf6_crc32(crcbuf, 16422));
    }
}

static void test_row_fields(void) {
    CHECK(strstr(ASWF6_ROW_FIELDS, "{\"name\":\"row_flags\",\"dtype\":\"uint16\",\"offset\":16414}") != NULL);
    CHECK(strstr(ASWF6_ROW_FIELDS, "{\"name\":\"sat_ch\",\"dtype\":\"uint16\",\"offset\":16416}") != NULL);
    CHECK(strstr(ASWF6_ROW_FIELDS, "{\"name\":\"timestamp\",\"dtype\":\"uint32\",\"unit\":\"unix_sec\",\"meaning\":\"row_end\",\"offset\":16386}") != NULL);
    CHECK(strstr(ASWF6_ROW_FIELDS, "\"covers\":16422,\"offset\":16422}]") != NULL);
    CHECK(count_str(ASWF6_ROW_FIELDS, "\"name\":") == 13);
}

static void test_trailer(void) {
    aswf6_trailer_t t;
    t.rows = 64;
    t.row_seq_first = 5;
    t.row_seq_last = 68;
    t.seg_seq = 9;
    t.rec_session = 0xCAFE;
    t.hdr_crc32 = 0xBEEF;
    t.sat_rows = 3;
    t.sat_lost_total = 4000;
    t.rows_lost_in = 2;
    t.seg_flags = 1;
    t.saved_at = 1700000000;

    uint8_t b[64];
    memset(b, 0, sizeof(b));
    aswf6_trailer_pack(b, &t);

    CHECK(memcmp(b, "ASWT", 4) == 0);
    CHECK(aswf6_get16(b + 4) == 1);
    CHECK(aswf6_get16(b + 6) == 64);
    CHECK(aswf6_get32(b + 8) == 64);
    CHECK(aswf6_get32(b + 12) == 5);
    CHECK(aswf6_get32(b + 16) == 68);
    CHECK(aswf6_get32(b + 20) == 9);
    CHECK(aswf6_get32(b + 24) == 0xCAFE);
    CHECK(aswf6_get32(b + 28) == 0xBEEF);
    CHECK(aswf6_get32(b + 36) == 3);
    CHECK(aswf6_get32(b + 40) == 4000);
    CHECK(aswf6_get32(b + 44) == 2);
    CHECK(aswf6_get32(b + 48) == 1);
    CHECK(aswf6_get32(b + 52) == 1700000000u);
    CHECK(aswf6_get32(b + 60) == aswf6_crc32(b, 60));

    {
        aswf6_trailer_t u;
        CHECK(aswf6_trailer_parse(b, &u));
        CHECK(u.sat_rows == 3);
    }

    b[8] ^= 1;
    {
        aswf6_trailer_t u2;
        CHECK(!aswf6_trailer_parse(b, &u2));
    }
}

static void test_hdr_stride_early(void) {
    static char buf[4096];
    aswf6_hdr_t h;
    make_hdr(&h);
    uint32_t c;
    CHECK(aswf6_hdr_build(buf, &h, &c));

    char head[320];
    memcpy(head, buf, 319);
    head[319] = '\0';
    CHECK(strstr(head, "\"row_stride\":16426") != NULL);
    CHECK(strstr(head, "\"version\":6") != NULL);
}

static void test_hdr_crc(void) {
    static char buf[4096];
    aswf6_hdr_t h;
    make_hdr(&h);
    uint32_t c;
    CHECK(aswf6_hdr_build(buf, &h, &c));

    buf[4095] = '\0';
    char *p = strstr(buf, ",\"hdr_crc32\":");
    CHECK(p != NULL);
    if (!p) return;
    size_t pos = (size_t)(p - buf);

    static uint8_t file[8 + 4096];
    memcpy(file, "ASWF", 4);
    file[4] = 0x00;
    file[5] = 0x10;
    file[6] = 0x00;
    file[7] = 0x00;
    memcpy(file + 8, buf, 4096);

    CHECK(aswf6_crc32(file, 8 + pos) == c);
    CHECK((uint32_t)strtoul(p + 13, NULL, 10) == c);

    {
        char *q = strstr((char *)file + 8, "1.5");
        CHECK(q != NULL);
        if (q) {
            q[0] = '2';
            CHECK(aswf6_crc32(file, 8 + pos) != c);
        }
    }
}

static void test_hdr_keys(void) {
    static char buf[4096];
    aswf6_hdr_t h;
    make_hdr(&h);
    uint32_t c;
    CHECK(aswf6_hdr_build(buf, &h, &c));
    buf[4095] = '\0';

    CHECK(strstr(buf, "\"kind\":\"segment\"") != NULL);
    CHECK(strstr(buf, "\"rec_session\":123") != NULL);
    CHECK(strstr(buf, "\"baseline_crc32\":3735928559") != NULL);
    CHECK(strstr(buf, "\"sat_policy\":\"clip\"") != NULL);
    CHECK(strstr(buf, "\"calibration\":[1.5,0.25,1e-07]") != NULL);
    CHECK(strstr(buf, "prev_rec_session") == NULL);

    {
        int last = 0;
        for (int i = 4094; i >= 0; i--) {
            unsigned char ch = (unsigned char)buf[i];
            if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r' && ch != '\0') {
                last = i;
                break;
            }
        }
        CHECK(buf[last] == '}');
    }

    h.is_segment = false;
    CHECK(aswf6_hdr_build(buf, &h, &c));
    buf[4095] = '\0';
    CHECK(strstr(buf, "\"kind\":\"export\"") != NULL);
    CHECK(strstr(buf, "baseline") == NULL);
}

static void test_session_id(void) {
    wf6_state_t s;
    memset(&s, 0, sizeof(s));
    wf6_new_session(&s, 1000, 5, false);
    uint32_t a = s.rec_session;
    wf6_new_session(&s, 2000, 5, true);
    CHECK(s.rec_session != a);
    uint32_t b = s.rec_session;
    wf6_new_session(&s, 2000, 5, true);
    CHECK(s.rec_session != b);
    CHECK(wf6_session_id(7, 3) != wf6_session_id(7, 4));
}

static void test_first_flags(void) {
    wf6_state_t s;
    memset(&s, 0, sizeof(s));
    wf6_new_session(&s, 1, 1, true);
    wf6_note_lost(&s, 3, ASWF6_F_GAP_RING);

    uint16_t f = wf6_writer_flags(&s, 3);
    CHECK((f & ASWF6_F_SESSION_FIRST) != 0);
    CHECK((f & ASWF6_F_REBOOT_BEFORE) != 0);
    CHECK((f & ASWF6_F_GAP_BEFORE) != 0);
    CHECK((f & ASWF6_F_GAP_RING) != 0);

    wf6_row_written(&s, 3);
    f = wf6_writer_flags(&s, 4);
    CHECK(f == 0);

    wf6_new_session(&s, 2, 2, false);
    f = wf6_writer_flags(&s, 0);
    CHECK(f == ASWF6_F_SESSION_FIRST);
}

static void test_producer_flags(void) {
    CHECK(wf6_producer_flags(0, true, false, true, 0) == ASWF6_F_DEVICE_RESET);
    CHECK(wf6_producer_flags(2, false, false, true, 0) == ASWF6_F_SAT);
    CHECK(wf6_producer_flags(0, false, true, true, 0) == ASWF6_F_DEV_TIME_BACK);
    CHECK(wf6_producer_flags(0, false, false, false, 0) == ASWF6_F_CLOCK_UNSYNCED);
    CHECK(wf6_producer_flags(0, false, false, true, ASWF6_F_RESYNC_BEFORE) == ASWF6_F_RESYNC_BEFORE);
}

static void test_nvs_commit(void) {
    wf6_nvs_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.set_u32 = fake_set_u32;
    ops.set_blob = fake_set_blob;
    ops.commit = fake_commit;

    g_nvs_log[0] = '\0';

    wf6_blob_t b;
    memset(&b, 0, sizeof(b));
    wf6_blob_opened(&b, 42, 9);

    wf6_nvs_commit(&ops, NULL, &b);

    CHECK(strcmp(g_nvs_log, "u32:seg_seq=42;blob:wf_seg:52;commit;") == 0);
    CHECK(wf6_blob_usable(&b, 42));
    CHECK(!wf6_blob_usable(&b, 43));

    {
        aswf6_hdr_t h;
        memset(&h, 0, sizeof(h));
        wf6_state_t s;
        memset(&s, 0, sizeof(s));
        s.rec_session = 77;
        wf6_hdr_from_state(&h, &b, 43, &s, 0);
        CHECK(!h.has_prev_seg_seq);
        CHECK(!h.has_prev_rec_session);
        CHECK(!h.has_prev_fin_err);
        CHECK(!h.has_prev_session_rows_lost);
    }
}

static void test_prev_lost(void) {
    wf6_blob_t b;
    memset(&b, 0, sizeof(b));

    wf6_blob_opened(&b, 5, 100);
    wf6_blob_finalized(&b, 0x02);
    wf6_blob_end_session(&b, 4);
    CHECK(b.have_prev_lost == 0);

    wf6_blob_opened(&b, 6, 100);
    wf6_blob_finalized(&b, 0);
    wf6_blob_end_session(&b, 4);
    wf6_blob_end_session(&b, 3);
    CHECK(b.have_prev_lost == 1);
    CHECK(b.prev_session_rows_lost == 7);

    wf6_state_t s;
    memset(&s, 0, sizeof(s));
    s.rec_session = 200;
    aswf6_hdr_t h;
    memset(&h, 0, sizeof(h));
    wf6_hdr_from_state(&h, &b, 6, &s, 0);
    CHECK(h.has_prev_session_rows_lost);
    CHECK(h.prev_session_rows_lost == 7);
    CHECK(h.has_prev_rec_session);
    CHECK(h.prev_rec_session == 100);
    CHECK(h.has_prev_fin_err);
    CHECK(h.prev_fin_err == 0);
    CHECK(h.prev_seg_seq == 6);

    wf6_blob_opened(&b, 7, 100);
    wf6_blob_not_finalized(&b);
    wf6_hdr_from_state(&h, &b, 7, &s, 0);
    CHECK(h.has_prev_fin_err);
    CHECK(h.prev_fin_err == 0x40);
    CHECK(!h.has_prev_session_rows_lost);
}

static void test_cleared(void) {
    wf6_blob_t b;
    memset(&b, 0, sizeof(b));
    wf6_blob_opened(&b, 9, 1);
    wf6_blob_finalized(&b, 0);
    wf6_blob_cleared(&b, 3, 9);
    wf6_blob_cleared(&b, 5, 12);

    CHECK((b.gap_causes & ASWF6_F_CLEARED) != 0);
    CHECK(b.cleared_min == 3);
    CHECK(b.cleared_max == 12);

    wf6_state_t s;
    memset(&s, 0, sizeof(s));
    s.rec_session = 2;
    aswf6_hdr_t h;
    memset(&h, 0, sizeof(h));
    wf6_hdr_from_state(&h, &b, 9, &s, 0);
    CHECK(h.has_cleared);
    CHECK(h.cleared_seq_min == 3);
    CHECK(h.cleared_seq_max == 12);
    CHECK((h.gap_causes & ASWF6_F_CLEARED) != 0);
}

static void test_gap_close(void) {
    wf6_state_t s;
    memset(&s, 0, sizeof(s));
    wf6_new_session(&s, 1, 1, false);
    CHECK(!wf6_must_close(&s, 0, 0));
    wf6_row_written(&s, 0);
    CHECK(!wf6_must_close(&s, 1, 1));
    CHECK(wf6_must_close(&s, 1, 2));
    CHECK(!wf6_must_close(&s, 0, 2));
}

static void test_clean(void) {
    uint8_t tr[64];
    aswf6_trailer_t tt;
    memset(&tt, 0, sizeof(tt));
    tt.rows = 2;
    tt.row_seq_first = 0;
    tt.row_seq_last = 1;
    tt.seg_seq = 1;
    tt.rec_session = 1;
    aswf6_trailer_pack(tr, &tt);

    long S = 16426;
    CHECK(wf6_clean(16410, 2 * 16410, NULL) == WF6_CLEAN_NULL);
    CHECK(wf6_clean(16426, 2 * S, tr) == WF6_CLEAN_FALSE);
    CHECK(wf6_clean(16426, 2 * S + 64, tr) == WF6_CLEAN_TRUE);
    CHECK(wf6_clean(16426, 2 * S + 100, tr) == WF6_CLEAN_FALSE);
    static uint8_t zero[64];
    memset(zero, 0, sizeof(zero));
    CHECK(wf6_clean(16426, 2 * S + 64, zero) == WF6_CLEAN_FALSE);
}

static void test_export_gap(void) {
    wf6_export_t e;
    memset(&e, 0, sizeof(e));
    uint16_t f = 0;

    CHECK(wf6_export_step(&e, true, &f));
    CHECK(f == 0);
    CHECK(!wf6_export_step(&e, false, &f));
    CHECK(!wf6_export_step(&e, false, &f));

    f = 0;
    CHECK(wf6_export_step(&e, true, &f));
    CHECK(f == (ASWF6_F_GAP_BEFORE | ASWF6_F_GAP_RING));
    CHECK(e.lost_in == 2);

    f = 0;
    wf6_export_step(&e, true, &f);
    CHECK(f == 0);
}

static void test_ring_slot(void) {
    uint32_t slot;
    CHECK(!wf6_ring_slot(5, 10, 4, 4, 2, &slot));
    for (uint32_t g = 6; g <= 9; g++) {
        CHECK(wf6_ring_slot(g, 10, 4, 4, 2, &slot));
        CHECK(slot == g % 4);
    }
    CHECK(!wf6_ring_slot(10, 10, 4, 4, 2, &slot));
}

static void test_rollback_v5(void) {
    const char *h = "{\"saved_rows\":0,\"version\":6,\"row_stride\":16426}";
    CHECK(wf6_parse_stride(h, 16384) == 16426);
    CHECK(wf6_parse_stride("{\"row_stride\":99999}", 16384) == 16384);
    CHECK(wf6_parse_stride("{}", 16384) == 16384);
    CHECK((16426 * 3 + 64) / wf6_parse_stride(h, 16384) == 3);
}

int main(void) {
    test_row_layout();
    test_row_fields();
    test_trailer();
    test_hdr_stride_early();
    test_hdr_crc();
    test_hdr_keys();
    test_session_id();
    test_first_flags();
    test_producer_flags();
    test_nvs_commit();
    test_prev_lost();
    test_cleared();
    test_gap_close();
    test_clean();
    test_export_gap();
    test_ring_slot();
    test_rollback_v5();

    if (g_fail == 0) {
        printf("test_aswf_v6: OK\n");
        return 0;
    }
    return 1;
}
