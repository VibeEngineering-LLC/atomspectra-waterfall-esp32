/* test_wf_room_age.c – host test for flash make-room / age eviction logic */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include <stddef.h>

#include "spectrogram.h"
#include "wf_v7_store.h"

#if __has_include("wf_room_plan.h")
#include "wf_room_plan.h"
#endif

#define U __attribute__((unused))

/* ---------- log / error stubs ---------- */
#define TAG "t"
#ifndef ESP_OK
#define ESP_OK 0
typedef int esp_err_t;
#endif
#define ESP_LOGE(tag, ...) ((void)0)
#define ESP_LOGW(tag, ...) ((void)0)
#define ESP_LOGI(tag, ...) ((void)0)

/* ---------- lock stubs ---------- */
#define LOCK()     ((void)0)
#define UNLOCK()   ((void)0)
#define FSLOCK()   ((void)0)
#define FSUNLOCK() ((void)0)

/* ---------- capacity / constants ---------- */
#define WF_REG_CAP WF_SEG_REG_MAX
#ifndef WF_FLASH_RESERVE
#define WF_FLASH_RESERVE (1024u * 1024u)
#endif
#ifndef WF_SETTINGS_NS
#define WF_SETTINGS_NS "x"
#endif
#define CALIB_COEFFS 5

#ifndef ASWF6_F_GAP_OPEN_FAIL
#define ASWF6_F_GAP_OPEN_FAIL 1
#endif
#ifndef ASWF6_F_GAP_WRITE_FAIL
#define ASWF6_F_GAP_WRITE_FAIL 2
#endif
#ifndef WF_FIN_ROW_WRITE
#define WF_FIN_ROW_WRITE 1u
#endif
#ifndef WF_FIN_ROW_FSYNC
#define WF_FIN_ROW_FSYNC 2u
#endif
#ifndef WF_FIN_NOT_FINALIZED
#define WF_FIN_NOT_FINALIZED 4u
#endif

/* ---------- NVS stubs ---------- */
typedef int nvs_handle_t;
#define NVS_READWRITE 1
U static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
    { (void)ns;(void)mode;(void)h; return 0; }
U static esp_err_t nvs_set_u32(nvs_handle_t h, const char *k, uint32_t v)
    { (void)h;(void)k;(void)v; return 0; }
U static esp_err_t nvs_commit(nvs_handle_t h)
    { (void)h; return 0; }
U static void nvs_close(nvs_handle_t h)
    { (void)h; }

/* ---------- shared state ---------- */
U static wf_status_t s_status;
U static wf_seg_reg_t s_seg_reg_arr[WF_REG_CAP];
U static wf_seg_reg_t *s_seg_reg = s_seg_reg_arr;
U static uint32_t disk_n, disk_first;   /* audit F3: segment files on disk while the registry is missing */
U static FILE *s_seg_fp;
U static uint32_t s_seg_cur = UINT32_MAX;
U static uint32_t s_seg_rows;
U static uint32_t s_seg_zombie = UINT32_MAX;
U static uint32_t s_seg_evicted_delivered;
U static uint32_t s_seg_row_err;
U static uint32_t s_last_fin_err;
U static uint32_t s_wf_epoch;
U static uint32_t s_open_row_seq;
U static uint32_t s_seg_open_fail;
U static uint32_t s_seg_rec_session;
U static uint32_t s_seg_interval;
U static int64_t  s_seg_opened_us;
U static bool s_seg_prep_done;
U static bool s_seg_has_cal;
U static float s_seg_cal[CALIB_COEFFS];
U static int   s_seg_cal_n;
U static char  s_seg_serial[8];
U static struct { uint32_t rec_session; } s_v6;
U static aswf8_writer s_v8;
U static uint8_t s_row_pack[16];
U static uint8_t *s_g64;   /* 1.2.44: NULL keeps the RAW16 path in this space/age harness */
uint32_t wf_v7_pack_row(const uint16_t *v, uint32_t n, uint8_t *out, size_t cap, uint8_t *code)
    { (void)v; (void)n; (void)out; (void)cap; (void)code; return 0; }
U static uint64_t s_write_samples;
U static uint64_t s_write_us_total;

typedef struct { float calibration[CALIB_COEFFS]; char serial_number[8]; } snap_t;
U static snap_t  s_snap_obj;
U static snap_t *s_snap = &s_snap_obj;

typedef struct { int fails; } wf_open_backoff_t;
U static wf_open_backoff_t s_open_backoff;

typedef struct { uint32_t ts; float dose; uint8_t dose_tag; } wf_row_meta_t;

/* ---------- wf_v7 globals (declared in header) ---------- */
uint64_t wf_v7_append_us;
uint64_t wf_v7_sync_us;

U static int append_rc;

uint64_t wf_v7_effective_free(uint64_t total, uint64_t used, uint64_t dup)
{
    (void)dup;
    return used > total ? 0 : total - used;
}

bool wf_v8_rotate_before(const aswf8_writer *w, uint32_t payload_len, uint64_t limit)
{
    (void)w; (void)payload_len; (void)limit;
    return false;
}

int wf_v8_append_sync(aswf8_writer *w, const aswf8_row *r, uint8_t tag, float dose,
                      uint8_t *buf, size_t len)
{
    (void)tag; (void)dose;
    (void)w; (void)r; (void)buf; (void)len;
    return append_rc;
}

/* ---------- simulated time ---------- */
static int64_t now_us;
int64_t esp_timer_get_time(void) { return now_us; }

/* ---------- simulated flash ---------- */
static uint64_t fs_total;
static uint64_t fs_used;
static int  info_mode;       /* 0 ok, 1 error, 2 total==0, 3 used==total, 4 used>total */
static int  info_fail_after; /* countdown; at 0 switches to mode 3 */
static bool unlink_frees = true;
static int  n_unlink;
static bool other_unlinking;

int esp_littlefs_info(const char *label, size_t *total, size_t *used)
{
    (void)label;
    if (info_fail_after > 0 && --info_fail_after == 0)
        info_mode = 3;
    switch (info_mode) {
    case 1:  return -1;
    case 2:  *total = 0; *used = 0; return 0;
    case 3:  *total = (size_t)fs_total; *used = (size_t)fs_total; return 0;
    case 4:  *total = (size_t)fs_total; *used = (size_t)fs_total + 4096u; return 0;
    default: *total = (size_t)fs_total; *used = (size_t)fs_used; return 0;
    }
}

/* ---------- registry helpers ---------- */
U static int reg_free_slot(void)
{
    if (!s_seg_reg) return -1;
    for (int i = 0; i < WF_REG_CAP; i++)
        if (!s_seg_reg[i].valid) return i;
    return -1;
}

U static int reg_find(uint32_t idx)
{
    if (!s_seg_reg) return -1;
    for (int i = 0; i < WF_REG_CAP; i++)
        if (s_seg_reg[i].valid && s_seg_reg[i].idx == idx) return i;
    return -1;
}
U static void reg_remove(uint32_t idx)
{
    int k = reg_find(idx);
    if (k >= 0) s_seg_reg[k].valid = false;
}

/* ---------- segment helpers ---------- */
U static uint32_t seg_oldest_completed(bool skip_zombie)
{
    (void)skip_zombie;
    if (!s_seg_reg) return disk_n ? disk_first : UINT32_MAX;   /* the firmware walks the disk, not the registry */
    uint32_t best = UINT32_MAX;
    for (int i = 0; i < WF_REG_CAP; i++) {
        if (s_seg_reg[i].valid && s_seg_reg[i].finalized &&
            s_seg_reg[i].idx != s_seg_cur) {
            if (s_seg_reg[i].idx < best) best = s_seg_reg[i].idx;
        }
    }
    return best;
}

U static void seg_path(char *p, size_t n, uint32_t idx)
{
    snprintf(p, n, "seg_%05u", idx);
}

U static bool pin_unlink_begin(uint32_t idx)
    { (void)idx; return true; }
U static void pin_unlink_end(uint32_t idx)
    { (void)idx; }
U static bool pin_any_unlinking(void)
    { return other_unlinking; }

U static bool quiet_unlink_path(const char *p)
{
    int idx = atoi(p + 4);   /* skip "seg_" */
    n_unlink++;
    if (!s_seg_reg) {
        if (disk_n) { disk_n--; disk_first++; if (unlink_frees && fs_used >= 1048576u) fs_used -= 1048576u; }
        return true;
    }
    if (unlink_frees) {
        int k = reg_find((uint32_t)idx);
        if (k >= 0) {
            uint64_t rb = ((uint64_t)s_seg_reg[k].bytes + 4095u) / 4096u * 4096u;
            if (fs_used >= rb) fs_used -= rb;
        }
    }
    return true;
}

/* finalize / open */
static int n_final;

static bool seg_finalize(void)
{
    int k = reg_find(s_seg_cur);
    if (k < 0) return false;
    s_seg_reg[k].finalized = true;
    s_seg_fp = NULL;
    s_seg_cur = UINT32_MAX;
    n_final++;
    s_status.seg_count++;
    return true;
}

static uint32_t next_idx;

static bool seg_open_new(void)
{
    int k = reg_free_slot();
    if (k < 0) return false;
    s_seg_reg[k].valid      = true;
    s_seg_reg[k].finalized  = false;
    s_seg_reg[k].idx        = next_idx;
    s_seg_reg[k].bytes      = 4096;
    s_seg_cur = next_idx++;
    s_seg_fp  = stdout;
    s_seg_rows = 0;
    s_seg_opened_us = now_us;
    s_seg_interval = s_status.interval_sec;
    fs_used += 4096;
    return true;
}

/* ---------- misc stubs ---------- */
U static void  wait_after_seg_close(void) {}
U static void  v6_seg_reset(void) {}
U static void  spectrum_get_meta(void *p) { (void)p; }
U static bool  calib_export_present(const void *s) { (void)s; return false; }
U static int   seg_cal_n(const void *s) { (void)s; return 0; }

/* ---------- misc macros used by firmware ---------- */
#define wf_row_is_current(a, b)   ((a) == (b))
#define wf6_must_close(...)       false
#define wf_seg_params_changed(...) false
#define wf_open_may_try(...)      true
#define wf_open_result(...)       ((void)0)
#define wf6_note_cause(...)       ((void)0)
#define wf6_note_lost(...)        ((void)0)
#define v6_seg_finalized(...)     ((void)0)
#define v6_row_account(...)       ((void)0)
#define reg_update_open(...)      ((void)0)
#define seg_reg_close_dropped(...) ((void)0)
#define aswf8_abort(...)          ((void)0)
#define reg_set_info(...)         ((void)0)   /* 1.2.45: record info of the open segment */
#include "wf_seg_info.h"
U static wf_seg_info_t s_seg_info;

/* ---------- pull in the real firmware functions ---------- */
#include "fn_wf_room.inc"

/* ---------- test helpers ---------- */
static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static void setup(int nseg, uint32_t seg_bytes)
{
    s_seg_reg = s_seg_reg_arr;
    memset(s_seg_reg_arr, 0, sizeof(s_seg_reg_arr));
    disk_n = 0;
    disk_first = 0;
    memset(&s_status, 0, sizeof(s_status));
    info_mode = 0;
    info_fail_after = 0;
    n_unlink = 0;
    n_final = 0;
    append_rc = 0;
    other_unlinking = false;
    unlink_frees = true;
    s_seg_fp = NULL;
    s_seg_cur = UINT32_MAX;
    s_seg_zombie = UINT32_MAX;
    s_seg_rows = 0;
    s_seg_evicted_delivered = 0;
    s_seg_row_err = 0;
    s_last_fin_err = 0;
    s_wf_epoch = 0;
    s_open_row_seq = 0;
    s_seg_open_fail = 0;
    s_seg_rec_session = 0;
    s_seg_interval = 0;
    s_seg_opened_us = 0;
    s_seg_prep_done = false;
    s_seg_has_cal = false;
    memset(s_seg_cal, 0, sizeof(s_seg_cal));
    s_seg_cal_n = 0;
    memset(s_seg_serial, 0, sizeof(s_seg_serial));
    memset(&s_v6, 0, sizeof(s_v6));
    memset(&s_v8, 0, sizeof(s_v8));
    memset(s_row_pack, 0, sizeof(s_row_pack));
    s_write_samples = 0;
    s_write_us_total = 0;
    memset(&s_snap_obj, 0, sizeof(s_snap_obj));
    s_snap = &s_snap_obj;
    memset(&s_open_backoff, 0, sizeof(s_open_backoff));
    wf_v7_append_us = 0;
    wf_v7_sync_us = 0;

    now_us = 1000000;
    fs_total = 3040u * 4096u;
    next_idx = (uint32_t)nseg;

    for (int i = 0; i < nseg; i++) {
        s_seg_reg[i].valid = true;
        s_seg_reg[i].finalized = true;
        s_seg_reg[i].idx = (uint32_t)i;
        s_seg_reg[i].bytes = seg_bytes;
    }
    fs_used = 2u * 4096u;
    for (int i = 0; i < nseg; i++)
        fs_used += (uint64_t)((seg_bytes + 4095u) / 4096u * 4096u);
}

static bool row(void)
{
    static uint8_t data[WF_ROW_BYTES];
    wf_row_meta_t m = {0};
    return seg_write_row(data, 5, 0.f, &m, 1, s_wf_epoch);
}

#define NEED (WF_ROW_BYTES + 512u + WF_FLASH_RESERVE)

/* ---------- test cases ---------- */
static void case_a(void)
{
    printf("case a\n");
    setup(3, 1000000);
    make_room(NEED);
    CHECK(n_unlink == 0);
}

static void case_b(void)
{
    printf("case b\n");
    setup(11, 1048576);
    make_room(NEED);
    CHECK(n_unlink == 1);
    CHECK(reg_find(0) < 0);
    CHECK(reg_find(1) >= 0);
    CHECK(s_status.seg_evicted == 1);
}

static void case_c(void)
{
    printf("case c\n");
    setup(11, 1048576);
    info_mode = 1;
    make_room(NEED);
    CHECK(n_unlink == 0);
}

static void case_d(void)
{
    printf("case d\n");
    setup(11, 1048576);
    info_mode = 2;
    make_room(NEED);
    CHECK(n_unlink == 0);
}

static void case_e(void)
{
    printf("case e\n");
    setup(5, 1000000);
    info_mode = 3;
    make_room(NEED);
    CHECK(n_unlink == 0);
}

static void case_f(void)
{
    printf("case f\n");
    setup(11, 1048576);
    fs_used = fs_total;
    info_mode = 0;
    make_room(NEED);
    CHECK(n_unlink >= 1);
    CHECK(fs_total - fs_used >= NEED);
}

static void case_g(void)
{
    printf("case g\n");
    setup(11, 1048576);
    unlink_frees = false;
    make_room(NEED);
    CHECK(n_unlink == 1);
}

static void case_h(void)
{
    printf("case h\n");
    setup(11, 1048576);
    fs_used += 1048576u / 2u;
    fs_used += 2u * 4096u;
    info_fail_after = 2;
    make_room(NEED);
    CHECK(n_unlink == 1);
}

static void case_i(void)
{
    printf("case i\n");
    setup(256, 4096);
    CHECK(row());
    CHECK(n_unlink == 1);
    CHECK(reg_find(0) < 0);
    CHECK(reg_find(1) >= 0);
    CHECK(s_seg_fp != NULL);
    CHECK(reg_find(256) >= 0);
}

static void case_j(void)
{
    printf("case j\n");
    setup(255, 4096);
    CHECK(row());
    CHECK(row());
    CHECK(n_unlink == 0);
}

static void case_k(void)
{
    printf("case k\n");
    setup(11, 1048576);
    other_unlinking = true;
    make_room(NEED);
    CHECK(n_unlink == 0);
}

static void case_l(void)
{
    printf("case l\n");
    setup(0, 0);
    row();
    now_us += 3599LL * 1000000LL;
    row();
    CHECK(n_final == 0);
}

static void case_m(void)
{
    printf("case m\n");
    setup(0, 0);
    row();
    now_us += 3600LL * 1000000LL;
    row();
    CHECK(n_final == 1);
    CHECK(s_seg_fp != NULL);
    row();
    CHECK(n_final == 1);
}

static void case_n(void)
{
    printf("case n\n");
    setup(0, 0);
    for (int i = 0; i < 13; i++) {
        row();
        now_us += 600LL * 1000000LL;
    }
    CHECK(n_final == 2);
}

static void case_o(void)
{
    printf("case o\n");
    setup(0, 0);
    row();
    append_rc = ASWF8_E_SYNC;
    row();
    CHECK((s_last_fin_err & WF_FIN_ROW_FSYNC) != 0);
    CHECK((s_last_fin_err & WF_FIN_ROW_WRITE) == 0);
    CHECK(s_status.write_errors == 1);
}

static void case_p(void)
{
    printf("case p: used > total (verify-a: unsigned wrap)\n");
    setup(11, 1048576);
    info_mode = 4;
    make_room(NEED);
    CHECK(n_unlink == 0);
}

/* age limit = max(3600, 4 * interval): no rotation one second before, rotation at it */
static void case_q(uint32_t step, int64_t limit_sec)
{
    printf("case q: interval %u, limit %d s\n", (unsigned)step, (int)limit_sec);
    setup(0, 0);
    s_status.interval_sec = step;
    row();
    now_us += (limit_sec - 1) * 1000000LL;
    row();
    CHECK(n_final == 0);
    now_us += 1000000LL;
    row();
    CHECK(n_final == 1);
}

/* ---------- main ---------- */
/* second pass F-B: without a registry the writer stores nothing and says so: a write error per row */
static void case_s(void)
{
    printf("case s\n");
    setup(3, 1000000);
    s_seg_reg = NULL;
    disk_n = 3;
    uint32_t e0 = s_status.write_errors;
    CHECK(!row());
    CHECK(!row());
    CHECK(s_status.write_errors == e0 + 2);
    CHECK(n_unlink == 0 && disk_n == 3);
    s_seg_reg = s_seg_reg_arr;
}
/* audit F3: the registry is missing (its allocation failed): make_room deletes nothing */
static void case_r(void)
{
    printf("case r\n");
    setup(11, 1048576);
    s_seg_reg = NULL;
    disk_n = 11;
    make_room(NEED);
    CHECK(n_unlink == 0);
    CHECK(disk_n == 11);
    s_seg_reg = s_seg_reg_arr;
}
int main(void)
{
    case_q(5, 3600);
    case_q(600, 3600);
    case_q(3600, 14400);
    case_a();
    case_b();
    case_c();
    case_d();
    case_e();
    case_f();
    case_g();
    case_h();
    case_i();
    case_j();
    case_k();
    case_l();
    case_m();
    case_n();
    case_o();
    case_p();

    case_s();
    case_r();
    if (g_fail == 0) {
        printf("ALL PASSED\n");
        return 0;
    }
    printf("%d CHECK(S) FAILED\n", g_fail);
    return 1;
}
