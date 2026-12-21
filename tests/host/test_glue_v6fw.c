/* tests/host/test_glue_v6fw.c
 * Хост-тест склейки прошивки: компилирует дословные копии функций (gen/*.inc)
 * и исполняет их с заглушками IDF.
 *
 * Сборка (из tests/host):
 *   cc -std=gnu11 -Wall -Wextra -O2 -Iglue -I. -I../../main -Iglue_fw \
 *      -o test_glue_v6fw test_glue_v6fw.c -lm
 */

#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"

/* ── 1. Системные include ─────────────────────────────────────────── */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define TAG "t"

/* ── 2. IDF-заглушки из glue/ ─────────────────────────────────────── */
#include "esp_log.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_random.h"

/* ── 3. Настоящие чистые заголовки прошивки ───────────────────────── */
#include "atomspectra.h"
#include "spectrogram.h"
#include "calib_export.h"
#include "wf_write_plan.h"
#include "wf_v6_plan.h"   /* сам включает aswf_v6.h, aswf_v6_hdr.h */

/* ── 4. Константы, которых нет в заголовках ───────────────────────── */
#ifndef WF_CHANNELS
#define WF_CHANNELS 8192
#endif
#ifndef CALIB_COEFFS
#define CALIB_COEFFS 6
#endif
#ifndef WF_ROW_BYTES
#define WF_ROW_BYTES (WF_CHANNELS * (int)sizeof(uint16_t))
#endif
#ifndef ASWF6_SPECTRUM
#define ASWF6_SPECTRUM WF_ROW_BYTES
#endif
#ifndef ASWF6_ROW_TAIL
#define ASWF6_ROW_TAIL 42
#endif
#ifndef WF_ROW_STRIDE
#define WF_ROW_STRIDE (ASWF6_SPECTRUM + ASWF6_ROW_TAIL)
#endif
#ifndef ASWF6_ROW_STRIDE
#define ASWF6_ROW_STRIDE WF_ROW_STRIDE
#endif
#ifndef ASWF6_TRAILER
#define ASWF6_TRAILER 64
#endif
#ifndef ASWF6_HDR_RESERVE
#define ASWF6_HDR_RESERVE 512
#endif
#ifndef WF_SEG_MAX_ROWS
#define WF_SEG_MAX_ROWS 64
#endif
#ifndef WF_FLASH_RESERVE
#define WF_FLASH_RESERVE (1024*1024)
#endif
#ifndef WF_SEG_PREP_ROW
#define WF_SEG_PREP_ROW (WF_SEG_MAX_ROWS/2)
#endif
#ifndef WF_SANE_EPOCH
#define WF_SANE_EPOCH 1700000000u
#endif
#ifndef WF_REG_CAP
#define WF_REG_CAP 16
#endif
#ifndef WF_SETTINGS_NS
#define WF_SETTINGS_NS "wf"
#endif
#ifndef STORAGE_PATH
#define STORAGE_PATH "/s"
#endif
#ifndef WF_BASELINE_BYTES
#define WF_BASELINE_BYTES (WF_CHANNELS * (int)sizeof(uint32_t))
#endif
#ifndef WF_FSYNC_MIN_SEC
#define WF_FSYNC_MIN_SEC 1
#endif
#ifndef WF_FIN_ROW_WRITE
#define WF_FIN_ROW_WRITE   1u
#endif
#ifndef WF_FIN_ROW_FSYNC
#define WF_FIN_ROW_FSYNC   2u
#endif
#ifndef WF_FIN_NOT_FINALIZED
#define WF_FIN_NOT_FINALIZED 0x40u
#endif
#ifndef WF_REF_FILE
#define WF_REF_FILE "/s/ref"
#endif


/* ── 5. NVS-заглушки ──────────────────────────────────────────────── */
typedef int nvs_handle_t;
#ifndef NVS_READWRITE
#define NVS_READWRITE 1
#endif
static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
{ (void)ns; (void)mode; if(h) *h = 0; return ESP_OK; }
static esp_err_t nvs_close(nvs_handle_t h) { (void)h; return ESP_OK; }
static esp_err_t nvs_set_u32(nvs_handle_t h, const char *k, uint32_t v)
{ (void)h;(void)k;(void)v; return ESP_OK; }
static esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *d, size_t l)
{ (void)h;(void)k;(void)d;(void)l; return ESP_OK; }
static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *d, size_t *l)
{ (void)h;(void)k;(void)d;(void)l; return ESP_FAIL; }

/* ── 6. Semaphore / Lock ──────────────────────────────────────────── */
typedef void *SemaphoreHandle_t;
static int g_lock_depth = 0;
#define LOCK()     (g_lock_depth++)
#define UNLOCK()   (g_lock_depth--)
#define FSLOCK()   ((void)0)
#define FSUNLOCK() ((void)0)

/* ── 7. HTTP-заглушки (вместо esp_http_server.h) ─────────────────── */
typedef struct { const char *query; } httpd_req_t;
typedef enum {
    HTTPD_404_NOT_FOUND = 404,
    HTTPD_500_INTERNAL_SERVER_ERROR = 500
} httpd_err_code_t;

static char   *g_out     = NULL;
static size_t  g_out_len = 0;
static int     g_err     = 0;

static esp_err_t httpd_resp_send_chunk(httpd_req_t *r, const char *buf, ssize_t len)
{
    (void)r;
    if (!buf || len <= 0) return ESP_OK;
    char *tmp = (char *)realloc(g_out, g_out_len + (size_t)len);
    if (!tmp) return ESP_FAIL;
    g_out = tmp;
    memcpy(g_out + g_out_len, buf, (size_t)len);
    g_out_len += (size_t)len;
    return ESP_OK;
}
static esp_err_t httpd_resp_send_err(httpd_req_t *r, httpd_err_code_t code, const char *msg)
{ (void)r;(void)msg; g_err = (int)code; return ESP_OK; }
static esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *t)
{ (void)r;(void)t; return ESP_OK; }
static esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *k, const char *v)
{ (void)r;(void)k;(void)v; return ESP_OK; }
static esp_err_t httpd_req_get_url_query_str(httpd_req_t *r, char *buf, size_t len)
{
    if (!r || !r->query) return ESP_FAIL;
    if (len > 0) { size_t n = strlen(r->query); if(n>=len) n=len-1; memcpy(buf,r->query,n); buf[n]=0; }
    return ESP_OK;
}
static esp_err_t httpd_query_key_value(const char *q, const char *key, char *out, size_t len)
{ (void)q;(void)key;(void)out;(void)len; return ESP_FAIL; }

/* ── 8. FreeRTOS-заглушки ─────────────────────────────────────────── */
typedef uint32_t TickType_t;
#ifndef pdMS_TO_TICKS
#define pdMS_TO_TICKS(x) (x)
#endif
static void vTaskDelay(TickType_t x) { (void)x; }
static void xSemaphoreGive(SemaphoreHandle_t h) { (void)h; }

/* ── 9. Тестовые глобальные переменные ────────────────────────────── */
static int   g_fin_calls  = 0;
static int   g_fw_calls   = 0;
static int   g_open_calls = 0;
static bool  g_fin_ok     = true;
static bool  g_fin_keeps_fp = false;   /* true: v6-style refusal that keeps the file open */

static bool  g_open_ok    = true;
static int64_t g_now_us   = 0;

static uint8_t g_last_pack[WF_ROW_STRIDE];
static FILE   *g_last_pack_fp = NULL;

/* ── 10. Состояние (static), как в spectrogram.c ──────────────────── */
static uint16_t       *s_ring       = NULL;
static uint32_t        s_capacity   = 0;
static uint32_t        s_head       = 0;
static uint32_t        s_count      = 0;
static uint16_t       *s_dur        = NULL;
static float          *s_temp       = NULL;
static wf_status_t     s_status;
static uint32_t        s_wf_epoch   = 0;
static FILE           *s_seg_fp     = NULL;
static uint32_t        s_seg_cur    = 0xFFFFFFFFu;
static uint32_t        s_seg_rows   = 0;
static bool            s_seg_prep_done = false;
static uint32_t        s_seg_interval = 0;
static bool            s_seg_has_cal  = false;
static double          s_seg_cal[CALIB_COEFFS];
static uint32_t        s_seg_row_err  = 0;
static uint32_t        s_last_fin_err = 0;
static int64_t         s_seg_last_fsync_us = 0;
static spectrum_data_t *s_snap   = NULL;
static uint8_t         *s_row_pack = NULL;
static uint32_t        s_seg_seq  = 0;
static uint32_t        *s_baseline = NULL;
static wf_open_backoff_t s_open_backoff;
static uint32_t        s_seg_open_fail = 0;
static float           s_dose_k    = 0.0f;
static float          *s_dose_lut  = NULL;
static int             s_dose_curve_n = 0;
static SemaphoreHandle_t s_lock    = NULL;
static SemaphoreHandle_t s_fs_lock = NULL;
static SemaphoreHandle_t s_fs_sig  = NULL;
static wf_seg_reg_t    s_seg_reg_arr[WF_REG_CAP];
static wf_seg_reg_t   *s_seg_reg = s_seg_reg_arr;   // pointer as in the firmware (F-B guard tests it)
static uint32_t        s_fs_flushed = 0;
static uint32_t        s_prev[WF_CHANNELS];
static uint32_t        s_prev_total = 0;
static uint32_t        s_prev_time  = 0;
static bool            s_prev_valid = false;
static bool            s_prev_live = false;
static bool            s_pre_rst_valid = false;
static bool            s_ref_pending  = false;
static uint32_t        s_wf_resync_seen = 0;
static int64_t         s_started_uptime_us = 0;
static bool            s_seg_zombie = false;
static uint32_t        s_seg_total_at_open = 0;
static bool            s_calib_changed = false;

/* ── 11. Функции-заглушки ─────────────────────────────────────────── */

static void wait_flash_quiet(void) {}




static bool seg_finalize(void)
{
    g_fin_calls++;
    if (!g_fin_ok) {
        if (g_fin_keeps_fp) return false;   /* v6-style refusal: the file stays open (start's abandon branch) */
        /* ASWF 7: aswf8_close/aswf8_abort always drop the file, even when the closure fails */
        if (s_seg_fp) { fclose(s_seg_fp); s_seg_fp = NULL; }
        s_seg_rows = 0;
        s_seg_cur  = 0xFFFFFFFFu;
        s_seg_prep_done = false;
        return false;
    }

    if (s_seg_fp) { fclose(s_seg_fp); s_seg_fp = NULL; }
    s_seg_rows = 0;
    s_seg_cur  = 0xFFFFFFFFu;
    s_seg_prep_done = false;
    return true;
}

static void wait_after_seg_close(void) {}
static void write_state(bool a) { (void)a; }

static void make_room(uint32_t n) { (void)n; }

static void reg_update_open(uint32_t seq, uint32_t rows, uint32_t sz, uint32_t next)
{ (void)seq;(void)rows;(void)sz;(void)next; }

static void seg_reg_close_dropped(uint32_t seq, uint32_t rows)
{ (void)seq;(void)rows; }

static void reg_clear_ranges(void)
{ memset(s_seg_reg_arr, 0, sizeof(s_seg_reg_arr)); }

static int reg_snapshot_locked(wf_seg_reg_t *out, int cap)
{ (void)out;(void)cap; return 0; }

static uint32_t seg_bytes_for_rows(uint32_t n) { return n * (uint32_t)WF_ROW_STRIDE; }

static bool seg_open_new(void)
{
    g_open_calls++;
    if (g_open_ok) {
        s_seg_fp = tmpfile();
        if (!s_seg_fp) return false;
        s_seg_cur = s_seg_seq;
        s_seg_rows = 0;
        s_seg_interval = s_status.interval_sec;
        s_seg_prep_done = false;
        return true;
    }
    return false;
}

static bool fwrite_quiet_slices(FILE *f, const uint8_t *p, size_t n)
{
    g_fw_calls++;
    size_t cp = n < sizeof(g_last_pack) ? n : sizeof(g_last_pack);
    memcpy(g_last_pack, p, cp);
    g_last_pack_fp = f;
    return fwrite(p, 1, n, f) == n;
}

/* Flash-quiet writer lock */
static bool flash_quiet_writer_lock(TickType_t ticks) { (void)ticks; return true; }
static TickType_t flash_quiet_writer_lock_ticks(void) { return 0; }
static void flash_quiet_writer_unlock(void) {}

/* esp_timer stub (если glue/esp_timer.h не даёт реализацию) */
int64_t glue_now_us;
static int g_rnd_depth = -1;       /* глубина LOCK в момент последнего вызова esp_random */
static uint32_t g_rnd_epoch = 0;   /* s_wf_epoch в этот момент (объявлен ниже, поэтому через extern-указатель) */
static uint32_t *g_rnd_epoch_src = NULL;
uint32_t esp_random(void)
{
    static uint32_t r = 0x5eed1234u;
    g_rnd_depth = g_lock_depth;
    if (g_rnd_epoch_src) g_rnd_epoch = *g_rnd_epoch_src;
    return r += 0x9e3779b9u;
}
int64_t esp_timer_get_time(void) { return g_now_us; }

/* HTTP I/O gate */
static bool http_io_gate_enter_or_503(httpd_req_t *r) { (void)r; return true; }
static void http_io_gate_leave(void) {}

/* Web export name */
static void web_build_export_name(char *buf, size_t len, const char *base)
{
    char ts[32];
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(ts, sizeof ts, "%Y%m%d_%H%M%S", &tm);
    snprintf(buf, len, "%s_%s", ts, base);
}

/* Heap caps (если glue не даёт) */
#ifndef MALLOC_CAP_SPIRAM
#define MALLOC_CAP_SPIRAM 0
#endif
void *heap_caps_malloc(size_t n, uint32_t caps) { (void)caps; return malloc(n); }
static void *heap_caps_calloc(size_t nm, size_t sz, uint32_t caps) { (void)caps; return calloc(nm, sz); }
void  heap_caps_free(void *p) { free(p); }

/* Spectrum helpers */
bool spectrum_get_meta(spectrum_data_t *sp)
{
    if (!sp) return false;
    memset(sp->calibration, 0, sizeof(sp->calibration));
    sp->serial_number[0] = 0;
    sp->valid = false;
    sp->calib_order = 0;
    return true;
}
bool spectrum_get_snapshot(spectrum_data_t *sp)
{
    if (!sp) return false;
    memset(sp, 0, sizeof(*sp));
    return true;
}
bool spectrum_get_snapshot_wf(spectrum_data_t *sp, uint32_t *resync)
{
    if (sp) memset(sp, 0, sizeof(*sp));
    if (resync) *resync = 0;
    return true;
}
static bool wf_base_zero(void) { return true; }

/* ── 11b. ASWF 7 writer (1.2.42, commit 0b511a3): segment rows go through wf_v8_append_sync,
   not fwrite_quiet_slices. The writer API is stubbed: g_fw_calls counts appended rows and
   g_last_row keeps the last appended row (session/seq/time/duration). seg_cal_n is the real
   function (extracted into fn_spectrogram.inc). ──────────────────── */
#include "wf_room_plan.h"   /* wf_seg_max_age_us (F14) */
#include "calib_autoread.h" /* calib_order_in_range, used by seg_cal_n */
#include "wf_v7_store.h"
static uint8_t      *s_g64 = NULL;   /* NULL: RAW16 payload (code 2), no G64 packing */
static int64_t       s_seg_opened_us = 0;
static aswf8_writer  s_v8;
static int           s_seg_cal_n = 0;
static char          s_seg_serial[sizeof(((spectrum_data_t *)0)->serial_number)];
static uint64_t      s_write_samples = 0, s_write_us_total = 0;
uint64_t wf_v7_append_us, wf_v7_sync_us;
static aswf8_row     g_last_row;
static int           g_append_rc = 0;
uint32_t wf_v7_pack_row(const uint16_t *v, uint32_t n, uint8_t *out, size_t cap, uint8_t *code)
{ (void)v; (void)n; (void)out; (void)cap; (void)code; return 0; }
bool wf_v8_rotate_before(const aswf8_writer *w, uint32_t payload_len, uint64_t limit)
{ (void)w; (void)payload_len; (void)limit; return false; }
int wf_v8_append_sync(aswf8_writer *w, const aswf8_row *row, uint8_t tag, float dose, uint8_t *work, size_t cap)
{
    (void)tag; (void)dose;
    (void)w; (void)work; (void)cap;
    g_fw_calls++;
    g_last_row = *row;
    g_last_pack_fp = s_seg_fp;
    return g_append_rc;
}
void aswf8_abort(aswf8_writer *w) { (void)w; }
/* 1.2.45: record info of the open segment (session/seq/time/step for the record list) */
#include "wf_seg_info.h"
static wf_seg_info_t s_seg_info;
static wf_seg_info_t g_last_info;
static void reg_set_info(uint32_t idx, const wf_seg_info_t *in) { (void)idx; g_last_info = *in; }
/* ── 12. Включение настоящего wf_v6_fw.inc ─────────────────────────── */
#include "../../main/wf_v6_fw.inc"

/* ── 13. Включение генерированных функций ─────────────────────────── */
#include "glue_fw/gen/fn_spectrogram.inc"
#include "glue_fw/gen/fn_export.inc"

/* ── 14. Тестовая инфраструктура ──────────────────────────────────── */

static int g_fail_count = 0;

#define CHECK(cond, name, fmt, ...) do { \
    if (!(cond)) { \
        printf("FAIL %s: ", name); \
        printf(fmt, ##__VA_ARGS__); \
        printf("\n"); \
        g_fail_count++; \
    } else { \
        printf("OK %s\n", name); \
    } \
} while(0)

static void free_g_out(void)
{
    free(g_out); g_out = NULL; g_out_len = 0;
}

static void reset_env(void)
{
    if (s_seg_fp) { fclose(s_seg_fp); s_seg_fp = NULL; }
    memset(&s_status, 0, sizeof(s_status));
    s_seg_fp  = NULL;
    s_seg_rows = 0;
    s_seg_cur  = 0xFFFFFFFFu;
    s_seg_prep_done = false;
    g_fin_calls = 0;
    g_fw_calls  = 0;
    g_open_calls = 0;
    g_fin_ok = true;
    g_fin_keeps_fp = false;

    g_open_ok = true;

    memset(&s_v6, 0, sizeof(s_v6));
    wf6_new_session(&s_v6, 0x1000u, 5, false);

    s_status.interval_sec = 5;
    s_seg_interval = 5;
    s_status.ready = true;
    s_wf_epoch = 1;
    s_seg_seq  = 5;
    s_dose_k = 0.0f;
    s_dose_lut = NULL;
    s_dose_curve_n = 0;
    free_g_out();
    memset(&s_open_backoff, 0, sizeof(s_open_backoff));
    s_seg_has_cal = false;
    memset(s_seg_cal, 0, sizeof(s_seg_cal));
    s_seg_row_err = 0;
    s_last_fin_err = 0;
    s_seg_last_fsync_us = 0;
    s_fs_flushed = 0;
    s_prev_valid = false;
    s_prev_live = false;
    s_pre_rst_valid = false;
    s_ref_pending = false;
    s_wf_resync_seen = 0;
    s_started_uptime_us = 0;
    s_seg_zombie = false;
    s_seg_total_at_open = 0;
    s_calib_changed = false;
    s_seg_open_fail = 0;
    s_lock = NULL;
    s_fs_lock = NULL;
    s_fs_sig = NULL;
    memset(s_seg_reg_arr, 0, sizeof(s_seg_reg_arr));

    /* ring */
    if (s_ring) { free(s_ring); s_ring = NULL; }
    if (s_dur)  { free(s_dur);  s_dur = NULL; }
    if (s_temp) { free(s_temp); s_temp = NULL; }
    if (s_meta) { free(s_meta); s_meta = NULL; }
    s_capacity = 0; s_head = 0; s_count = 0;

    if (s_snap) { free(s_snap); s_snap = NULL; }
    s_snap = (spectrum_data_t *)calloc(1, sizeof(spectrum_data_t));

    if (s_row_pack) { free(s_row_pack); s_row_pack = NULL; }
    s_row_pack = (uint8_t *)malloc(WF_ROW_STRIDE);

    if (!s_baseline) s_baseline = (uint32_t *)calloc(WF_CHANNELS, sizeof(uint32_t));
    memset(s_prev, 0, sizeof(s_prev));
    s_prev_total = 0;
    s_prev_time = 0;

    g_now_us = 0;
    g_err = 0;
}

/* ── 15. Тесты ────────────────────────────────────────────────────── */

/* T1: export_snapshot передаёт rec_session */
static void test_p1_export_rec_session(void)
{
    reset_env();
    s_v6.rec_session = 0xABCD1234u;

    wf_status_t st;
    uint32_t ep;
    spectrogram_export_snapshot(NULL, 0, NULL, 0, &st, &ep);
    CHECK(st.rec_session == 0xABCD1234u, "T1", "st.rec_session=0x%08x expected 0xABCD1234",
          (unsigned)st.rec_session);
}

/* T2: export в файл содержит rec_session в каждой строке и в трейлере */
static void test_p1_export_file_rec_session(void)
{
    reset_env();
    s_v6.rec_session = 0xABCD1234u;

    s_capacity = 8;
    s_ring = (uint16_t *)calloc((size_t)s_capacity * WF_CHANNELS, sizeof(uint16_t));
    s_dur  = (uint16_t *)calloc(s_capacity, sizeof(uint16_t));
    s_temp = (float *)calloc(s_capacity, sizeof(float));
    s_meta = (wf_row_meta_t *)calloc(s_capacity, sizeof(wf_row_meta_t));

    s_head = 3;
    s_count = 3;
    s_status.total_rows = 3;
    s_status.ring_count = 3;
    s_status.interval_sec = 5;
    s_wf_epoch = 1;

    for (int i = 0; i < 3; i++) {
        s_dur[i] = 5;
        s_meta[i].ts = 1700000100u + (uint32_t)i;
    }

    httpd_req_t req = {0};
    h_export_aswf(&req);

    /* Parse g_out */
    size_t hdr_total = 8 + ASWF6_HDR_RESERVE;
    bool ok = g_out_len >= hdr_total + (size_t)3 * WF_ROW_STRIDE + ASWF6_TRAILER;
    if (!ok) {
        CHECK(false, "T2", "g_out_len=%zu too short (need >= %zu)", g_out_len,
              hdr_total + 3u*WF_ROW_STRIDE + ASWF6_TRAILER);
        free_g_out();
        return;
    }

    size_t row_base = hdr_total;
    bool all_session_ok = true;
    for (int i = 0; i < 3; i++) {
        size_t off = row_base + (size_t)i * WF_ROW_STRIDE + 16406; /* rec_session offset */
        uint32_t rs;
        memcpy(&rs, g_out + off, 4);
        if (rs != 0xABCD1234u) { all_session_ok = false; break; }
    }
    CHECK(all_session_ok, "T2", "row rec_session mismatch");

    /* trailer rec_session at offset 24 */
    size_t trail_off = row_base + (size_t)3 * WF_ROW_STRIDE + 24;
    uint32_t trs;
    memcpy(&trs, g_out + trail_off, 4);
    CHECK(trs == 0xABCD1234u, "T2", "trailer rec_session=0x%08x expected 0xABCD1234",
          (unsigned)trs);

    /* header contains "rec_session":2882343476 */
    bool hdr_found = false;
    {
        const char *needle = "\"rec_session\":2882343476";
        size_t nl = strlen(needle);
        size_t search_end = 8 + ASWF6_HDR_RESERVE;
        for (size_t i = 0; i + nl <= search_end; i++) {
            if (memcmp(g_out + i, needle, nl) == 0) { hdr_found = true; break; }
        }
    }
    CHECK(hdr_found, "T2", "header lacks rec_session:2882343476");

    free_g_out();
}

/* T3: gap + finalize fail → строка не пишется в старый файл */
static void test_p2_gap_finalize_fail_no_write(void)
{
    reset_env();
    s_seg_fp = tmpfile();
    s_seg_cur = 7;
    s_seg_rows = 3;
    s_seg_rec_session = s_v6.rec_session;
    s_v6.has_written = true;
    s_v6.last_seq = 2;
    g_fin_ok = false;

    uint8_t row[WF_ROW_BYTES];
    memset(row, 0, sizeof(row));
    wf_row_meta_t meta = {0};

    bool res = seg_write_row(row, 5, 20.0f, &meta, 10, s_wf_epoch);

    CHECK(g_fin_calls >= 1, "T3", "g_fin_calls=%d expected >=1", g_fin_calls);
    /* ASWF 7: a failed closure drops the old file; the row goes into a NEW file, never the old one */
    CHECK(res == true, "T3", "seg_write_row returned false, expected the row in a new file");
    CHECK(g_open_calls == 1, "T3", "g_open_calls=%d expected 1 (new file after the failed closure)", g_open_calls);
    CHECK(g_fw_calls == 1 && g_last_pack_fp == s_seg_fp, "T3", "row not written into the newly opened file (calls=%d)", g_fw_calls);

}
/* T4: смена параметров + finalize fail → строка не пишется */
static void test_p2_params_change_finalize_fail_no_write(void)
{
    reset_env();
    s_seg_fp = tmpfile();
    s_seg_cur = 7;
    s_seg_rows = 3;
    s_seg_rec_session = s_v6.rec_session;
    s_v6.has_written = true;
    s_v6.last_seq = 2;
    s_seg_interval = 5;
    s_status.interval_sec = 10;  /* смена интервала */
    g_fin_ok = false;

    uint8_t row[WF_ROW_BYTES];
    memset(row, 0, sizeof(row));
    wf_row_meta_t meta = {0};

    bool res = seg_write_row(row, 5, 20.0f, &meta, 3, s_wf_epoch);

    CHECK(g_fin_calls >= 1, "T4", "g_fin_calls=%d expected >=1 (interval change closes the file)", g_fin_calls);
    CHECK(res == true, "T4", "seg_write_row returned false, expected the row in a new file");
    CHECK(g_open_calls == 1, "T4", "g_open_calls=%d expected 1", g_open_calls);
    CHECK(g_fw_calls == 1 && g_last_pack_fp == s_seg_fp, "T4", "row not written into the newly opened file (calls=%d)", g_fw_calls);

}
/* T5: start форсирует close, изоляция сессии */
static void test_p2_start_forced_close_and_session_isolation(void)
{
    reset_env();
    s_seg_fp = tmpfile();
    s_seg_cur = 7;
    s_seg_rows = 3;
    s_seg_rec_session = s_v6.rec_session;
    s_v6.has_written = true;
    s_v6.last_seq = 2;
    g_fin_ok = false; /* 6 отказов финализации */
    g_fin_keeps_fp = true; /* exercise start's abandon branch (v6-style refusal) */


    uint32_t old_sess = s_v6.rec_session;

    /* prepare: s_fs_flushed >= s_status.total_rows so the 60-iter loop exits */
    s_fs_flushed = s_status.total_rows; /* both 0 */
    s_status.ready = true;

    int rc = spectrogram_start();
    CHECK(rc == 0, "T5", "spectrogram_start returned %d", rc);
    CHECK(g_fin_calls == 6, "T5", "g_fin_calls=%d expected 6", g_fin_calls);
    CHECK(s_seg_fp == NULL, "T5", "start left the previous segment open (rows of the new session would go into it)");
    CHECK(s_v6.rec_session != old_sess, "T5", "rec_session not changed (0x%08x)",
          (unsigned)s_v6.rec_session);

    /* Now write a row with the NEW session */
    g_fin_ok = true;
    g_open_ok = true;

    uint8_t row[WF_ROW_BYTES];
    memset(row, 0, sizeof(row));
    wf_row_meta_t meta = {0};

    bool wres = seg_write_row(row, 5, 20.0f, &meta, 0, s_wf_epoch);
    CHECK(wres == true, "T5", "seg_write_row returned false after start");
    CHECK(g_fw_calls == 1, "T5", "g_fw_calls=%d expected 1", g_fw_calls);

    if (g_fw_calls == 1) {
        uint32_t rs_in_pack = g_last_row.session;   /* ASWF 7 row header carries the session */
        CHECK(rs_in_pack == s_v6.rec_session, "T5",
              "row session=0x%08x != s_v6.rec_session=0x%08x",
              (unsigned)rs_in_pack, (unsigned)s_v6.rec_session);
        CHECK(s_seg_rec_session == s_v6.rec_session, "T5",
              "s_seg_rec_session=0x%08x != s_v6.rec_session=0x%08x",
              (unsigned)s_seg_rec_session, (unsigned)s_v6.rec_session);
    }
}
/* T6: dose совпадает в сегменте и export */
static void test_p2_dose_same_in_segment_and_export(void)
{
    /* Scenario A: dur=0 → dose = NaN (both must match bit-wise) */
    reset_env();

    uint16_t sp[WF_CHANNELS];
    for (int i = 0; i < WF_CHANNELS; i++) sp[i] = (uint16_t)(i % 7);
    s_dose_k = 2.0f;

    /* Write to segment */
    wf_row_meta_t meta = {0};
    meta.dose = spectrogram_compute_dose_rate(sp, 0);   /* dose is computed once, at capture */
    s_seg_fp = tmpfile();

    s_seg_cur = 7;
    s_seg_rows = 0;
    bool wr = seg_write_row((const uint8_t *)sp, 0, 20.0f, &meta, 0, s_wf_epoch);
    CHECK(wr == true, "T6a", "seg_write_row failed");
    if (g_fw_calls >= 1) {
        float dose_seg;
        memcpy(&dose_seg, &meta.dose, 4);   /* ASWF 7 rows carry no dose: the captured row meta is the reference */


        /* Export the same row from ring */
        s_capacity = 4;
        s_ring = (uint16_t *)calloc((size_t)s_capacity * WF_CHANNELS, sizeof(uint16_t));
        s_dur  = (uint16_t *)calloc(s_capacity, sizeof(uint16_t));
        s_temp = (float *)calloc(s_capacity, sizeof(float));
        s_meta = (wf_row_meta_t *)calloc(s_capacity, sizeof(wf_row_meta_t));
        s_head = 1;
        s_count = 1;
        s_status.total_rows = 1;
        s_status.ring_count = 1;
        s_status.interval_sec = 5;
        s_dur[0] = 0;
        s_meta[0] = meta;
        memcpy(s_ring, sp, sizeof(sp));

        httpd_req_t req = {0};
        h_export_aswf(&req);

        size_t row0_off = 8 + ASWF6_HDR_RESERVE;
        if (g_out_len >= row0_off + WF_ROW_STRIDE) {
            float dose_exp;
            memcpy(&dose_exp, g_out + row0_off + 16398, 4);
            CHECK(memcmp(&dose_seg, &dose_exp, 4) == 0, "T6a",
                  "dose_seg bits != dose_exp bits (dur=0, expect NaN==NaN)");
        } else {
            CHECK(false, "T6a", "export output too short");
        }
        free_g_out();
    }

    /* Scenario B: dur=7, dose curve changes between write and export */
    reset_env();

    s_dose_k = 2.0f;
    wf_row_meta_t meta_b = {0};
    meta_b.dose = spectrogram_compute_dose_rate(sp, 7);   /* captured with k=2.0 */

    s_seg_fp = tmpfile();

    s_seg_cur = 7;
    s_seg_rows = 0;
    s_dose_k = 3.0f;   /* кривая сменилась после захвата строки, до записи сегмента и выдачи */
    bool wr2 = seg_write_row((const uint8_t *)sp, 7, 20.0f, &meta_b, 0, s_wf_epoch);
    CHECK(wr2 == true, "T6b", "seg_write_row failed (scenario B)");
    if (g_fw_calls >= 1) {
        float dose_seg_b;
        memcpy(&dose_seg_b, &meta_b.dose, 4);   /* export must keep the captured dose after the curve changed */


        /* Change dose curve, then export */
        s_dose_k = 3.0f;

        s_capacity = 4;
        s_ring = (uint16_t *)calloc((size_t)s_capacity * WF_CHANNELS, sizeof(uint16_t));
        s_dur  = (uint16_t *)calloc(s_capacity, sizeof(uint16_t));
        s_temp = (float *)calloc(s_capacity, sizeof(float));
        s_meta = (wf_row_meta_t *)calloc(s_capacity, sizeof(wf_row_meta_t));
        s_head = 1;
        s_count = 1;
        s_status.total_rows = 1;
        s_status.ring_count = 1;
        s_status.interval_sec = 7;
        s_dur[0] = 7;
        s_meta[0] = meta_b;
        memcpy(s_ring, sp, sizeof(sp));

        httpd_req_t req = {0};
        h_export_aswf(&req);

        size_t row0_off = 8 + ASWF6_HDR_RESERVE;
        if (g_out_len >= row0_off + WF_ROW_STRIDE) {
            float dose_exp_b;
            memcpy(&dose_exp_b, g_out + row0_off + 16398, 4);
            CHECK(memcmp(&dose_seg_b, &dose_exp_b, 4) == 0, "T6b",
                  "dose_seg != dose_exp (dur=7, k changed)");
        } else {
            CHECK(false, "T6b", "export output too short (scenario B)");
        }
        free_g_out();
    }
}

/* ── 16. main ─────────────────────────────────────────────────────── */
/* T7: открытый файл прошлой сессии (finalize возможен) закрывается до записи строки новой сессии */
static void test_p2_session_mismatch_closes(void)
{
    reset_env();
    s_seg_fp = tmpfile();
    s_seg_cur = 7;
    s_seg_rows = 3;
    s_seg_rec_session = s_v6.rec_session;   /* сессия открытого файла */
    wf6_new_session(&s_v6, 0x2000u, 6, false);   /* новая сессия: row_seq с 0, разрыва нет */
    uint8_t row[WF_ROW_BYTES];
    memset(row, 0, sizeof(row));
    wf_row_meta_t meta = {0};
    bool res = seg_write_row(row, 5, 20.0f, &meta, 0, s_wf_epoch);
    CHECK(res == true, "T7", "seg_write_row returned false");
    CHECK(g_fin_calls == 1, "T7", "g_fin_calls=%d expected 1 (old file closed first)", g_fin_calls);
    CHECK(s_seg_rec_session == s_v6.rec_session, "T7", "row of the new session went into the old file");
}

/* T8: Start меняет rec_session под LOCK и до s_wf_epoch++ (export берёт их вместе под LOCK) */
static void test_p2_start_session_under_lock_before_epoch(void)
{
    reset_env();
    g_rnd_epoch_src = &s_wf_epoch;
    g_rnd_depth = -1;
    uint32_t epoch_before = s_wf_epoch;
    s_fs_flushed = s_status.total_rows;
    int rc = spectrogram_start();
    CHECK(rc == 0, "T8", "spectrogram_start returned %d", rc);
    CHECK(g_rnd_depth >= 1, "T8", "new session created outside LOCK (depth=%d)", g_rnd_depth);
    CHECK(g_rnd_epoch == epoch_before, "T8", "new session created after s_wf_epoch++ (epoch %u -> %u)",
          (unsigned)epoch_before, (unsigned)g_rnd_epoch);
    CHECK(s_wf_epoch == epoch_before + 1, "T8", "epoch not incremented");
    CHECK(g_lock_depth == 0, "T8", "LOCK imbalance %d", g_lock_depth);
}

int main(void)
{
    /* Allocate s_row_pack and s_snap used by included code */
    if (!s_row_pack) s_row_pack = (uint8_t *)malloc(WF_ROW_STRIDE);
    if (!s_snap)     s_snap     = (spectrum_data_t *)calloc(1, sizeof(spectrum_data_t));
    if (!s_baseline) s_baseline = (uint32_t *)calloc(WF_CHANNELS, sizeof(uint32_t));
    test_p1_export_rec_session();
    test_p1_export_file_rec_session();
    test_p2_gap_finalize_fail_no_write();
    test_p2_params_change_finalize_fail_no_write();
    test_p2_start_forced_close_and_session_isolation();
    test_p2_dose_same_in_segment_and_export();
    test_p2_session_mismatch_closes();
    test_p2_start_session_under_lock_before_epoch();
    if (g_fail_count > 0) {
        printf("\n%d TEST(S) FAILED\n", g_fail_count);
        free(g_out);
        return 1;
    }
    printf("\nALL OK\n");
    free(g_out);
    return 0;
}
