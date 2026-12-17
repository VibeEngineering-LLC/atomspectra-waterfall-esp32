/* Host test of the 1.2.44 row encoder, reader and boot recovery (real firmware code). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>

#include "wf_v7_store.h"
#include "wf_v7_read.h"
#include "vendor/aswf7/aswf7_resume.h"

void *heap_caps_malloc(size_t n, uint32_t caps) { (void)caps; return malloc(n); }
void *heap_caps_realloc(void *p, size_t n, uint32_t caps) { (void)caps; return realloc(p, n); }
void heap_caps_free(void *p) { free(p); }

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #e); exit(1); } } while (0)

#define CH 8192

static int t_sync(FILE *f, void *c) { (void)c; return fflush(f) ? -1 : 0; }

/* global row store */
static uint16_t *g_rows;
static uint64_t *g_dur;
static uint32_t g_n;

/* global header JSON */
static uint8_t g_json[4096];
static uint32_t g_json_len;

/* reader result globals */
static int g_last_rc = 0;
static int g_last_completed = 0;

/* PRNG: xorshift64* */
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) {
    g_rng ^= g_rng >> 12;
    g_rng ^= g_rng << 25;
    g_rng ^= g_rng >> 27;
    uint64_t r = g_rng * 0x2545F4914F6CDD1Dull;
    return (uint32_t)(r >> 32);
}

/* binomial thinning */
static uint32_t thin(uint32_t c, uint32_t num, uint32_t den) {
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < c; i++)
        if (rnd() % den < num) cnt++;
    return cnt;
}

/* load a board file into dst, copy JSON header once */
static size_t load_board(const char *path, uint16_t *dst, size_t max_rows) {
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);

    /* read json_len (LE u32 at offset 8) and JSON (at offset 32) */
    uint8_t hdr[32];
    CHECK(fread(hdr, 1, 32, f) == 32);
    uint32_t json_len = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8) |
                        ((uint32_t)hdr[10] << 16) | ((uint32_t)hdr[11] << 24);
    CHECK(json_len < 4096);
    if (g_json_len == 0) {
        CHECK(fseek(f, 32, SEEK_SET) == 0);
        CHECK(fread(g_json, 1, json_len, f) == (size_t)json_len);
        g_json_len = json_len;
    }

    /* open reader and iterate rows */
    wf_v7_cursor_t c = {0};
    CHECK(wf_v7_read_open(f, &c));
    CHECK(c.channels == CH);

    uint16_t *buf = malloc(CH * sizeof(uint16_t));
    size_t k = 0;
    int rc;
    while (k < max_rows && (rc = wf_v7_read_next(f, &c, buf, CH, NULL)) == 1) {
        memcpy(dst + k * CH, buf, CH * sizeof(uint16_t));
        k++;
    }
    printf("board %s: rows=%zu rc=%d completed=%d\n", path, k, rc, c.completed ? 1 : 0);
    fclose(f);
    return k;
}

/* build 360 synthetic rows from real data */
static void build_rows(uint16_t *real, size_t nreal) {
    CHECK(nreal > 0);
    g_n = 360;

    for (uint32_t r = 0; r < 360; r++) {
        uint16_t *base = real + (r % nreal) * CH;
        if (r < 120) {
            for (uint32_t i = 0; i < CH; i++)
                g_rows[r * CH + i] = (uint16_t)thin(base[i], 5, 600);
            g_dur[r] = 5000000ull;
        } else if (r < 240) {
            for (uint32_t i = 0; i < CH; i++)
                g_rows[r * CH + i] = (uint16_t)thin(base[i], 60, 600);
            g_dur[r] = 60000000ull;
        } else if (r < 340) {
            memcpy(g_rows + r * CH, base, CH * sizeof(uint16_t));
            g_dur[r] = 600000000ull;
        } else if (r < 350) {
            uint16_t *base2 = real + ((r + 1) % nreal) * CH;
            for (uint32_t i = 0; i < CH; i++) {
                uint32_t s = (uint32_t)base[i] + (uint32_t)base2[i];
                g_rows[r * CH + i] = (s > 65535u) ? (uint16_t)65535u : (uint16_t)s;
            }
            g_dur[r] = 1200000000ull;
        } else if (r == 350) {
            memset(g_rows + r * CH, 0, CH * sizeof(uint16_t));
            g_dur[r] = 5000000ull;
        } else {
            for (uint32_t i = 0; i < CH; i++)
                g_rows[r * CH + i] = (uint16_t)(rnd() | 0x8000u);
            g_dur[r] = 5000000ull;
        }
    }
}

/* write rows first..first+count-1 into segment files */
static uint32_t write_rows(const char *prefix, uint32_t first, uint32_t count,
                           bool close_last, uint32_t *files,
                           uint64_t *payload_sum, uint32_t *n64, uint32_t *n2) {
    uint8_t *pack = malloc(WF_V7_PACK_BYTES(CH));
    uint8_t *work = malloc(WF_V7_WORK_BYTES);
    CHECK(pack && work);

    aswf7_writer w = {0};
    FILE *f = NULL;
    uint32_t file_idx = 0;
    char name[512];

    snprintf(name, sizeof(name), "%s_%u.aswf", prefix, file_idx);
    f = fopen(name, "w+b");
    CHECK(f != NULL);
    CHECK(aswf7_create(&w, f, g_json, g_json_len, CH, ASWF7_MASK_APPEND, t_sync, NULL) == 0);

    for (uint32_t r = first; r < first + count; r++) {
        uint8_t code = 0;
        uint32_t len = wf_v7_pack_row(g_rows + r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &code);
        CHECK(len > 0);
        CHECK(code == 64 || code == 2);
        CHECK(code != 64 || len < 2 * CH);
        if (code == 64) (*n64)++; else (*n2)++;
        (*payload_sum) += len;

        if (wf_v7_rotate_before(&w, len, WF_SEG_MAX_BYTES)) {
            CHECK(aswf7_close(&w) == 0);
            file_idx++;
            memset(&w, 0, sizeof(w));
            snprintf(name, sizeof(name), "%s_%u.aswf", prefix, file_idx);
            f = fopen(name, "w+b");
            CHECK(f != NULL);
            CHECK(aswf7_create(&w, f, g_json, g_json_len, CH, ASWF7_MASK_APPEND, t_sync, NULL) == 0);
        }

        aswf7_row row = {
            .t = INT64_C(17000000000000000) + (int64_t)r * INT64_C(50000000),
            .d_us = g_dur[r],
            .session = 42,
            .seq = r,
            .code = code,
            .payload = pack,
            .payload_len = len,
        };
        CHECK(wf_v7_append_sync(&w, &row, work, WF_V7_WORK_BYTES) == 0);
    }

    if (close_last)
        CHECK(aswf7_close(&w) == 0);
    else
        aswf7_abort(&w);

    *files = file_idx + 1;
    return file_idx + 1;
}

/* read and verify a file against g_rows starting at first_row */
static uint32_t read_check(const char *name, uint32_t first_row, uint64_t *sums) {
    FILE *f = fopen(name, "rb");
    CHECK(f != NULL);
    wf_v7_cursor_t c = {0};
    CHECK(wf_v7_read_open(f, &c));
    CHECK(c.channels == CH);

    uint16_t *buf = malloc(CH * sizeof(uint16_t));
    int rc;
    uint32_t n = 0;
    while ((rc = wf_v7_read_next(f, &c, buf, CH, NULL)) == 1) {
        CHECK(memcmp(buf, g_rows + (first_row + n) * CH, CH * sizeof(uint16_t)) == 0);
        for (uint32_t i = 0; i < CH; i++)
            sums[i] += buf[i];
        n++;
    }
    g_last_rc = rc;
    g_last_completed = c.completed ? 1 : 0;
    fclose(f);
    return c.rows;
}

/* strict SDK open test */
static bool strict_ok(const char *name, uint64_t *count) {
    FILE *f = fopen(name, "r+b");
    if (!f) return false;
    aswf7_resume_state *hist = calloc(1, sizeof(aswf7_resume_state));
    aswf7_scan_buffer *scratch = calloc(1, sizeof(aswf7_scan_buffer));
    CHECK(hist && scratch);
    aswf7_writer w = {0};
    int rc = aswf7_resume(&w, f, hist, scratch, t_sync, NULL);
    if (rc == 0) {
        *count = w.count;
        aswf7_abort(&w);
    } else {
        fprintf(stderr, "strict rc=%d %s\n", rc, name);
        fclose(f);
    }
    free(hist);
    free(scratch);
    return rc == 0;
}

/* file helpers */
static long fsize(const char *name) {
    FILE *f = fopen(name, "rb");
    CHECK(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    return sz;
}

static uint8_t *slurp(const char *name, long *n) {
    FILE *f = fopen(name, "rb");
    CHECK(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)sz);
    CHECK(buf != NULL);
    CHECK(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *n = sz;
    return buf;
}

static void put(const char *name, const uint8_t *b, long n) {
    FILE *f = fopen(name, "wb");
    CHECK(f != NULL);
    CHECK(fwrite(b, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
}

/* ─── roundtrip mode ─────────────────────────────────────────────────── */
static void mode_roundtrip(int argc, char **argv) {
    /* 1. load real data */
    uint16_t *real = malloc(64 * CH * sizeof(uint16_t));
    CHECK(real != NULL);
    size_t total_real = 0;
    for (int i = 2; i < argc; i++) {
        size_t k = load_board(argv[i], real + total_real * CH, 64 - total_real);
        total_real += k;
    }
    CHECK(total_real > 0);
    printf("total_real_rows=%zu\n", total_real);

    /* 2. build + write */
    g_rows = malloc(360 * CH * sizeof(uint16_t));
    g_dur = malloc(360 * sizeof(uint64_t));
    CHECK(g_rows && g_dur);
    build_rows(real, total_real);

    uint32_t files = 0, n64 = 0, n2 = 0;
    uint64_t payload_sum = 0;
    write_rows("rt", 0, 360, true, &files, &payload_sum, &n64, &n2);

    /* 3. read back + strict per file */
    uint64_t *sums = calloc(CH, sizeof(uint64_t));
    uint32_t first_row = 0, rows_total = 0;
    for (uint32_t k = 0; k < files; k++) {
        char name[512];
        snprintf(name, sizeof(name), "rt_%u.aswf", k);
        uint32_t rows_k = read_check(name, first_row, sums);
        CHECK(g_last_rc == 0);
        CHECK(g_last_completed == 1);
        uint64_t cnt;
        CHECK(strict_ok(name, &cnt) && cnt == rows_k);
        first_row += rows_k;
        rows_total += rows_k;
    }
    CHECK(rows_total == 360);

    /* 4. verify sums */
    uint64_t *src = calloc(CH, sizeof(uint64_t));
    uint64_t sum_all = 0;
    for (uint32_t r = 0; r < 360; r++)
        for (uint32_t i = 0; i < CH; i++)
            src[i] += g_rows[r * CH + i];
    for (uint32_t i = 0; i < CH; i++) {
        CHECK(sums[i] == src[i]);
        sum_all += src[i];
    }

    /* 5. print results */
    long total_fsize = 0;
    for (uint32_t k = 0; k < files; k++) {
        char name[512];
        snprintf(name, sizeof(name), "rt_%u.aswf", k);
        total_fsize += fsize(name);
    }

    uint8_t *pack = malloc(WF_V7_PACK_BYTES(CH));
    uint32_t p5 = 0, p60 = 0, p600 = 0;
    for (uint32_t r = 0; r < 120; r++) { uint8_t c; p5 += wf_v7_pack_row(g_rows + r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &c); }
    for (uint32_t r = 120; r < 240; r++) { uint8_t c; p60 += wf_v7_pack_row(g_rows + r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &c); }
    for (uint32_t r = 240; r < 340; r++) { uint8_t c; p600 += wf_v7_pack_row(g_rows + r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &c); }

    printf("rows_written=360 rows_read=%" PRIu32 " files=%" PRIu32 " strict_ok=%" PRIu32 "\n", rows_total, files, files);
    printf("codes: g64=%" PRIu32 " raw16=%" PRIu32 "\n", n64, n2);
    printf("sum_all_channels=%" PRIu64 " channel_mismatch=0 element_mismatch=0\n", sum_all);
    printf("mean_payload_bytes=%" PRIu64 " mean_file_bytes_per_row=%ld\n", payload_sum / 360, total_fsize / 360);
    printf("mean_payload_5s=%u mean_payload_60s=%u mean_payload_600s=%u\n", p5 / 120, p60 / 120, p600 / 100);
    printf("PASS roundtrip\n");
}

/* ─── torn mode ──────────────────────────────────────────────────────── */
static void torn_case(const char *tag, uint32_t nrows, uint32_t first, uint8_t want_code) {
    uint8_t *pack = malloc(WF_V7_PACK_BYTES(CH));
    uint8_t *work = malloc(WF_V7_WORK_BYTES);
    CHECK(pack && work);

    /* write nrows-1 rows, then the last row separately */
    aswf7_writer w = {0};
    FILE *f = fopen("torn_base.aswf", "w+b");
    CHECK(f != NULL);
    CHECK(aswf7_create(&w, f, g_json, g_json_len, CH, ASWF7_MASK_APPEND, t_sync, NULL) == 0);

    for (uint32_t r = first; r < first + nrows - 1; r++) {
        uint8_t code = 0;
        uint32_t len = wf_v7_pack_row(g_rows + r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &code);
        CHECK(len > 0);
        CHECK(!wf_v7_rotate_before(&w, len, WF_SEG_MAX_BYTES));
        aswf7_row row = {
            .t = INT64_C(17000000000000000) + (int64_t)r * INT64_C(50000000),
            .d_us = g_dur[r], .session = 42, .seq = r,
            .code = code, .payload = pack, .payload_len = len,
        };
        CHECK(wf_v7_append_sync(&w, &row, work, WF_V7_WORK_BYTES) == 0);
    }

    fflush(f);
    long before = fsize("torn_base.aswf");

    /* append last row */
    uint32_t last_r = first + nrows - 1;
    uint8_t last_code = 0;
    uint32_t len = wf_v7_pack_row(g_rows + last_r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &last_code);
    CHECK(len > 0);
    CHECK(last_code == want_code);
    aswf7_row row = {
        .t = INT64_C(17000000000000000) + (int64_t)last_r * INT64_C(50000000),
        .d_us = g_dur[last_r], .session = 42, .seq = last_r,
        .code = last_code, .payload = pack, .payload_len = len,
    };
    CHECK(wf_v7_append_sync(&w, &row, work, WF_V7_WORK_BYTES) == 0);

    long after = fsize("torn_base.aswf");
    CHECK(after > before);
    aswf7_abort(&w);

    /* slurp full file */
    long full_len;
    uint8_t *full = slurp("torn_base.aswf", &full_len);
    CHECK(full_len == after);

    /* test each cut */
    int recovered = 0;
    uint64_t *sums_tmp = calloc(CH, sizeof(uint64_t));

    for (long c = before; c <= after; c++) {
        put("torn.aswf", full, c);

        bool rec = wf_v7_recover_file("torn.aswf");
        uint64_t want = (c == after) ? nrows : nrows - 1;

        CHECK(rec);
        uint64_t cnt;
        CHECK(strict_ok("torn.aswf", &cnt) && cnt == want);
        uint32_t rows = read_check("torn.aswf", first, sums_tmp);
        CHECK(rows == (uint32_t)want && g_last_rc == 0 && g_last_completed);
        long sz;
        uint8_t *recd = slurp("torn.aswf", &sz);
        CHECK(sz >= before);
        CHECK(memcmp(recd, full, (size_t)before) == 0);
        FILE *tf = fopen("rcv.tmp", "rb");
        CHECK(tf == NULL);
        recovered++;

        /* emulate firmware continuing in a new segment */
        long torn_sz = fsize("torn.aswf");
        FILE *nf = fopen("next.aswf", "w+b");
        CHECK(nf != NULL);
        aswf7_writer nw = {0};
        CHECK(aswf7_create(&nw, nf, g_json, g_json_len, CH, ASWF7_MASK_APPEND, t_sync, NULL) == 0);

        uint32_t next_row = first + (uint32_t)want;
        if (next_row < 360) {
            uint8_t ncode = 0;
            uint32_t nlen = wf_v7_pack_row(g_rows + next_row * CH, CH, pack, WF_V7_PACK_BYTES(CH), &ncode);
            CHECK(nlen > 0);
            aswf7_row nrow = {
                .t = INT64_C(17000000000000000) + (int64_t)next_row * INT64_C(50000000),
                .d_us = g_dur[next_row], .session = 42, .seq = next_row,
                .code = ncode, .payload = pack, .payload_len = nlen,
            };
            CHECK(wf_v7_append_sync(&nw, &nrow, work, WF_V7_WORK_BYTES) == 0);
        }
        CHECK(aswf7_close(&nw) == 0);
        uint64_t nc;
        CHECK(strict_ok("next.aswf", &nc) && nc == 1);
        CHECK(fsize("torn.aswf") == torn_sz);
    }

    printf("torn %s: code=%u cuts=%ld recovered=%d lost_whole_rows=0\n",
           tag, (unsigned)last_code, after - before + 1, recovered);
    CHECK(recovered == (int)(after - before + 1));
    printf("PASS torn %s\n", tag);
}

static void refuse_case(void) {
    uint8_t *pack = malloc(WF_V7_PACK_BYTES(CH));
    uint8_t *work = malloc(WF_V7_WORK_BYTES);
    CHECK(pack && work);

    aswf7_writer w = {0};
    FILE *f = fopen("refuse_base.aswf", "w+b");
    CHECK(f != NULL);
    CHECK(aswf7_create(&w, f, g_json, g_json_len, CH, ASWF7_MASK_APPEND, t_sync, NULL) == 0);

    for (uint32_t r = 200; r <= 239; r++) {
        uint8_t code = 0;
        uint32_t len = wf_v7_pack_row(g_rows + r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &code);
        CHECK(len > 0);
        CHECK(!wf_v7_rotate_before(&w, len, WF_SEG_MAX_BYTES));
        aswf7_row row = {
            .t = INT64_C(17000000000000000) + (int64_t)r * INT64_C(50000000),
            .d_us = g_dur[r], .session = 42, .seq = r,
            .code = code, .payload = pack, .payload_len = len,
        };
        CHECK(wf_v7_append_sync(&w, &row, work, WF_V7_WORK_BYTES) == 0);
    }

    fflush(f);
    aswf7_abort(&w);

    long n;
    uint8_t *full = slurp("refuse_base.aswf", &n);

    /* find 20th occurrence of "ROW7" */
    uint32_t oc = 0;
    long off = -1;
    for (long i = 0; i <= n - 4; i++) {
        if (memcmp(full + i, "ROW7", 4) == 0) {
            oc++;
            if (oc == 20) { off = i; break; }
        }
    }
    CHECK(off >= 0);
    CHECK(off + 60 < n);
    full[off + 60] ^= 0x55;

    /* cut tail: write n-7 bytes */
    put("refuse.aswf", full, n - 7);

    /* stale temp */
    put("rcv.tmp", (const uint8_t *)"x", 1);

    /* save a copy of the bytes written */
    uint8_t *saved = malloc((size_t)(n - 7));
    CHECK(saved != NULL);
    memcpy(saved, full, (size_t)(n - 7));

    /* recovery must refuse */
    CHECK(!wf_v7_recover_file("refuse.aswf"));

    long m;
    uint8_t *cur = slurp("refuse.aswf", &m);
    CHECK(m == n - 7 && memcmp(cur, full, (size_t)m) == 0);

    /* temp removed */
    FILE *tf = fopen("rcv.tmp", "rb");
    CHECK(tf == NULL);

    free(saved);
    free(pack);
    free(work);
    printf("PASS refuse corrupt+torn: original unchanged\n");
}
/* F1 of release gate 1.2.44: a damaged length field near the end of a G64 file hides complete rows;
 * recovery must refuse and leave the original byte-identical, as the old recover did (report case: 6 rows, row 4 length = 48+4*CH). */
static void lenbad_case(void)
{
    uint8_t *pack = (uint8_t *)malloc(WF_V7_PACK_BYTES(CH));
    uint8_t *work = (uint8_t *)malloc(WF_V7_WORK_BYTES);
    CHECK(pack != NULL);
    CHECK(work != NULL);

    FILE *f = fopen("lenbad_base.aswf", "w+b");
    CHECK(f != NULL);
    aswf7_writer w = {0};
    CHECK(aswf7_create(&w, f, g_json, g_json_len, CH, ASWF7_MASK_APPEND, t_sync, NULL) == 0);

    for (int r = 240; r < 246; r++) {
        uint8_t code = 0;
        uint32_t len = wf_v7_pack_row(g_rows + (size_t)r * CH, CH, pack, WF_V7_PACK_BYTES(CH), &code);
        CHECK(len > 0 && code == 64);
        CHECK(!wf_v7_rotate_before(&w, len, WF_SEG_MAX_BYTES));
        aswf7_row row = {
            .t           = INT64_C(17000000000000000) + (int64_t)r * INT64_C(50000000),
            .d_us        = g_dur[r],
            .session     = 42,
            .seq         = r,
            .code        = code,
            .payload     = pack,
            .payload_len = len
        };
        CHECK(wf_v7_append_sync(&w, &row, work, WF_V7_WORK_BYTES) == 0);
    }
    fflush(f);
    aswf7_abort(&w);

    long n;
    uint8_t *full = slurp("lenbad_base.aswf", &n);
    CHECK(full != NULL);

    long off[6];
    off[0] = -1;
    for (long i = 0; i <= n - 4; i++) {
        if (memcmp(full + i, "ROW7", 4) == 0) { off[0] = i; break; }
    }
    CHECK(off[0] >= 0);
    for (int k = 0; k < 5; k++) {
        off[k + 1] = off[k] + (long)aswf7_get_u32(full + off[k] + 4);
    }
    for (int k = 0; k < 6; k++) {
        CHECK(off[k] + 48 <= n);
        CHECK(memcmp(full + off[k], "ROW7", 4) == 0);
    }
    CHECK(off[5] + (long)aswf7_get_u32(full + off[5] + 4) == n);

    const uint32_t bad_len = 48u + 4u * (uint32_t)CH;

    for (int v = 0; v < 3; v++) {
        uint8_t *b = (uint8_t *)malloc((size_t)n);
        CHECK(b != NULL);
        memcpy(b, full, (size_t)n);

        unsigned expected;
        if (v == 0) {
            aswf7_put_u32(b + off[3] + 4, bad_len);
            expected = 3;
        } else if (v == 1) {
            aswf7_put_u32(b + off[5] + 4, bad_len);
            expected = 5;
        } else {
            aswf7_put_u32(b + off[3] + 4, bad_len);
            b[off[3] + 60] ^= 0x55;
            b[off[5]] ^= 0x01;
            expected = 3;
        }

        put("lenbad.aswf", b, n);
        put("rcv.tmp", (const uint8_t *)"x", 1);

        FILE *fr = fopen("lenbad.aswf", "rb");
        CHECK(fr != NULL);
        wf_v7_cursor_t c = {0};
        CHECK(wf_v7_read_open(fr, &c));
        unsigned rows = 0;
        while (wf_v7_read_next(fr, &c, NULL, 0, NULL) == 1) {
            rows++;
        }
        CHECK(rows == expected);
        CHECK(!c.completed);
        fclose(fr);

        CHECK(!wf_v7_recover_file("lenbad.aswf"));

        long m;
        uint8_t *cur = slurp("lenbad.aswf", &m);
        CHECK(cur != NULL);
        CHECK(m == n && memcmp(cur, b, (size_t)n) == 0);
        free(cur);

        FILE *tf = fopen("rcv.tmp", "rb");
        CHECK(tf == NULL);

        printf("PASS lenbad v%d: rows_before_damage=%u original unchanged\n", v, (unsigned)expected);

        free(b);
    }

    free(full);
    free(pack);
    free(work);
}
static void mode_torn(int argc, char **argv) {
    /* load real data */
    uint16_t *real = malloc(64 * CH * sizeof(uint16_t));
    CHECK(real != NULL);
    size_t total_real = 0;
    for (int i = 2; i < argc; i++) {
        size_t k = load_board(argv[i], real + total_real * CH, 64 - total_real);
        total_real += k;
    }
    CHECK(total_real > 0);

    /* build rows */
    g_rows = malloc(360 * CH * sizeof(uint16_t));
    g_dur = malloc(360 * sizeof(uint64_t));
    CHECK(g_rows && g_dur);
    build_rows(real, total_real);

    /* torn last row: G64 (A, B across the 256-row block), RAW16 (C); every cut must recover */
    torn_case("A", 40, 240, 64);
    torn_case("B", 257, 0, 64);
    torn_case("C", 32, 320, 2);
    refuse_case();
    lenbad_case();

    /* board recovery check */
    uint16_t *buf = malloc(CH * sizeof(uint16_t));
    for (int i = 2; i < argc; i++) {
        /* copy board to board_copy.aswf */
        long blen;
        uint8_t *bdata = slurp(argv[i], &blen);
        put("board_copy.aswf", bdata, blen);

        /* count rows before */
        FILE *bf = fopen("board_copy.aswf", "rb");
        CHECK(bf != NULL);
        wf_v7_cursor_t bc = {0};
        CHECK(wf_v7_read_open(bf, &bc));
        int rc;
        uint32_t a = 0;
        while ((rc = wf_v7_read_next(bf, &bc, buf, CH, NULL)) == 1) a++;
        fclose(bf);

        /* recover */
        bool rec = wf_v7_recover_file("board_copy.aswf");

        /* count rows after */
        bf = fopen("board_copy.aswf", "rb");
        CHECK(bf != NULL);
        wf_v7_cursor_t ac = {0};
        CHECK(wf_v7_read_open(bf, &ac));
        uint32_t b = 0;
        while ((rc = wf_v7_read_next(bf, &ac, buf, CH, NULL)) == 1) b++;
        fclose(bf);
        CHECK(b >= a);

        printf("board_recover %s: rows_before=%" PRIu32 " recover=%d rows_after=%" PRIu32 "\n",
               argv[i], a, rec ? 1 : 0, b);
    }
}

/* ─── main ───────────────────────────────────────────────────────────── */
int main(int argc, char **argv) {
    CHECK(argc >= 3);
    const char *mode = argv[1];
    if (strcmp(mode, "roundtrip") == 0) {
        mode_roundtrip(argc, argv);
    } else if (strcmp(mode, "torn") == 0) {
        mode_torn(argc, argv);
    } else {
        return 2;
    }
    return 0;
}
