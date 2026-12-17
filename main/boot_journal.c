#include "boot_journal.h"

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <stdarg.h>
#include <inttypes.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "nvs.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

/* ─────────────────────────── constants ─────────────────────────── */

#define BJ_MAGIC   0x424A524Eu
#define BJ_VERSION 1u
#define BJ_NS      "bootjrnl"
#define BJ_KEY     "j"
#define BJ_N       32u
#define BJ_FW      16
#define BJ_SAVE_IV 300  /* seconds between periodic saves */
#define BJ_TASK_PRIO 1
#define BJ_TASK_STACK 3072
#define BJ_TIMER_PERIOD_US (30u * 1000000u)

/* ─────────────────────────── types ─────────────────────────────── */

typedef struct {
    uint32_t boot_no;
    int64_t  start_unix;
    uint32_t run_s;
    uint8_t  reset_reason;
    char     fw[BJ_FW];
} bj_entry_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint64_t total_s;
    uint32_t boots;
    uint32_t head;   /* next write index */
    uint32_t count;  /* 0..32 */
} bj_hdr_t;

typedef struct {
    bj_hdr_t   hdr;
    bj_entry_t e[BJ_N];
} bj_blob_t;

/* ─────────────────────────── globals ───────────────────────────── */

static bj_blob_t           g_st;
static uint64_t            g_total_at_boot;
static SemaphoreHandle_t   g_mtx;
static TaskHandle_t        g_task;
static esp_timer_handle_t  g_tmr;
static bool                g_ok;          /* true after successful init */
static int64_t             g_last_save_us;

/* ─────────────────────────── helpers ───────────────────────────── */

static const char *bj_reason_str(uint8_t r)
{
    switch ((esp_reset_reason_t)r) {
    case ESP_RST_POWERON:      return "POWERON";
    case ESP_RST_EXT:     return "EXT";
    case ESP_RST_SW:           return "SW";
    case ESP_RST_PANIC:   return "PANIC";
    case ESP_RST_INT_WDT:      return "INT_WDT";
    case ESP_RST_TASK_WDT:     return "TASK_WDT";
    case ESP_RST_WDT:      return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:     return "BROWNOUT";
    case ESP_RST_SDIO:         return "SDIO";
    default:                        return "OTHER";
    }
}

/* vsnprintf that tracks a running offset; returns new offset or -1 */
static int bj_vsn(char *buf, size_t cap, size_t off, const char *fmt, va_list ap)
{
    if (off >= cap) return -1;
    int n = vsnprintf(buf + off, cap - off, fmt, ap);
    if (n < 0 || (size_t)n >= cap - off) return -1;
    return (int)(off + (size_t)n);
}

static int bj_sn(char *buf, size_t cap, size_t off, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = bj_vsn(buf, cap, off, fmt, ap);
    va_end(ap);
    return r;
}

static int bj_sn_fw(char *buf, size_t cap, size_t off, const char *fw)
{
    /* Replace '"', '\\', and bytes < 0x20 with '_' */
    char tmp[BJ_FW + 1];
    size_t len = 0;
    for (size_t i = 0; fw[i] != '\0' && i < BJ_FW; i++) {
        unsigned char c = (unsigned char)fw[i];
        if (c == '"' || c == '\\' || c < 0x20) c = '_';
        tmp[len++] = (char)c;
    }
    tmp[len] = '\0';
    return bj_sn(buf, cap, off, "\"%s\"", tmp);
}

/* ─────────────────────────── NVS I/O ───────────────────────────── */

static bool g_dirty;        /* state must be saved at the next tick */
static bool g_load_failed;  /* stored journal could not be read: never save over it, retry the read */
typedef enum { BJ_LOADED, BJ_ABSENT, BJ_READ_ERR } bj_load_t;

static esp_err_t bj_nvs_save(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(BJ_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        ESP_LOGW("bootjrnl", "nvs_open RW failed: %s", esp_err_to_name(e));
        return e;
    }
    e = nvs_set_blob(h, BJ_KEY, &g_st, sizeof(g_st));
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e != ESP_OK) {
        ESP_LOGW("bootjrnl", "nvs save failed: %s", esp_err_to_name(e));
        return e;
    }
    g_last_save_us = esp_timer_get_time();
    g_dirty = false;
    return ESP_OK;
}

static bj_load_t bj_load(bj_blob_t *dst)
{
    memset(dst, 0, sizeof(*dst));
    nvs_handle_t h;
    esp_err_t e = nvs_open(BJ_NS, NVS_READONLY, &h);
    if (e == ESP_ERR_NVS_NOT_FOUND) return BJ_ABSENT;
    if (e != ESP_OK) {
        ESP_LOGW("bootjrnl", "nvs_open RO failed: %s", esp_err_to_name(e));
        return BJ_READ_ERR;
    }
    size_t sz = 0;
    e = nvs_get_blob(h, BJ_KEY, NULL, &sz);
    if (e == ESP_ERR_NVS_NOT_FOUND) { nvs_close(h); return BJ_ABSENT; }
    if (e != ESP_OK) {
        ESP_LOGW("bootjrnl", "nvs_get_blob size failed: %s", esp_err_to_name(e));
        nvs_close(h);
        return BJ_READ_ERR;
    }
    if (sz != sizeof(*dst)) {
        ESP_LOGW("bootjrnl", "blob size mismatch: %zu != %zu", sz, sizeof(*dst));
        nvs_close(h);
        return BJ_ABSENT;
    }
    e = nvs_get_blob(h, BJ_KEY, dst, &sz);
    nvs_close(h);
    if (e != ESP_OK) {
        ESP_LOGW("bootjrnl", "nvs_get_blob read failed: %s", esp_err_to_name(e));
        memset(dst, 0, sizeof(*dst));
        return BJ_READ_ERR;
    }
    if (dst->hdr.magic != BJ_MAGIC || dst->hdr.version != BJ_VERSION ||
        dst->hdr.head >= BJ_N || dst->hdr.count > BJ_N) {
        ESP_LOGW("bootjrnl", "bad header in stored blob");
        memset(dst, 0, sizeof(*dst));
        return BJ_ABSENT;
    }
    return BJ_LOADED;
}

static void bj_append(const bj_entry_t *cur)
{
    g_st.hdr.magic = BJ_MAGIC;
    g_st.hdr.version = BJ_VERSION;
    g_total_at_boot = g_st.hdr.total_s;
    g_st.hdr.boots++;
    g_st.e[g_st.hdr.head] = *cur;
    g_st.e[g_st.hdr.head].boot_no = g_st.hdr.boots;
    g_st.hdr.head = (g_st.hdr.head + 1u) % BJ_N;
    if (g_st.hdr.count < BJ_N) g_st.hdr.count++;
    g_dirty = true;
}

/* retry reading the stored blob; caller holds g_mtx and g_load_failed is true */
static void bj_retry_load(void)
{
    bj_blob_t *tmp = heap_caps_malloc(sizeof(*tmp), MALLOC_CAP_SPIRAM);
    if (tmp == NULL) return;
    bj_load_t r = bj_load(tmp);
    if (r != BJ_READ_ERR) {
        g_load_failed = false;
        g_dirty = true;
        if (r == BJ_LOADED) {
            /* preserve the in-flight boot entry before overwriting g_st */
            bj_entry_t cur = g_st.e[(g_st.hdr.head + BJ_N - 1u) % BJ_N];
            g_st = *tmp;
            bj_append(&cur);
            g_st.hdr.total_s = g_total_at_boot + cur.run_s;
        }
    }
    heap_caps_free(tmp);
}

/* ─────────────────────────── tick ──────────────────────────────── */

static void bj_tick(void)
{
    uint32_t up_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
    xSemaphoreTake(g_mtx, portMAX_DELAY);

    if (g_st.hdr.count > 0) {
        bj_entry_t *en = &g_st.e[(g_st.hdr.head + BJ_N - 1u) % BJ_N];
        if (en->start_unix == 0) {
            time_t t = time(NULL);
            if (t > 1700000000) {
                en->start_unix = (int64_t)t - (int64_t)up_s;
                g_dirty = true;
            }
        }
        en->run_s = up_s;
        g_st.hdr.total_s = g_total_at_boot + (uint64_t)up_s;
    }

    if (g_load_failed) bj_retry_load();

    if (!g_load_failed &&
        (g_dirty || esp_timer_get_time() - g_last_save_us >= (int64_t)BJ_SAVE_IV * 1000000LL)) {
        if (bj_nvs_save() != ESP_OK) g_dirty = true; /* retried at next 30 s tick */
    }

    xSemaphoreGive(g_mtx);
}

/* ─────────────────────────── timer & task ──────────────────────── */

static void bj_tmr_cb(void *arg)
{
    (void)arg;
    if (g_task) xTaskNotifyGive(g_task);
}

static void bj_task_fn(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        bj_tick();
    }
}

/* ─────────────────────────── public API ────────────────────────── */

void boot_journal_init(const char *fw_version)
{
    if (g_ok) return; /* idempotent */

    if (!g_mtx) {
        g_mtx = xSemaphoreCreateMutex();
        if (g_mtx == NULL) {
            ESP_LOGE("bootjrnl", "mutex create failed");
            return;
        }
    }

    g_load_failed = (bj_load(&g_st) == BJ_READ_ERR);

    bj_entry_t cur = {0};
    cur.reset_reason = (uint8_t)esp_reset_reason();
    if (fw_version != NULL) {
        size_t len = strlen(fw_version);
        if (len >= (size_t)BJ_FW) len = (size_t)BJ_FW - 1;
        memcpy(cur.fw, fw_version, len);
        cur.fw[len] = '\0';
    }
    bj_append(&cur);

    if (g_load_failed) {
        ESP_LOGW("bootjrnl", "stored journal unreadable: kept, not overwritten");
    } else {
        xSemaphoreTake(g_mtx, portMAX_DELAY);
        esp_err_t e = bj_nvs_save();
        xSemaphoreGive(g_mtx);
        if (e != ESP_OK) {
            ESP_LOGW("bootjrnl", "initial save failed: %s", esp_err_to_name(e));
        }
    }

    /* periodic 30 s timer nudges the task */
    const esp_timer_create_args_t targs = { .callback = bj_tmr_cb, .name = "bj_tmr" };
    esp_err_t te = esp_timer_create(&targs, &g_tmr);
    if (te != ESP_OK) {
        ESP_LOGW("bootjrnl", "timer create failed: %s", esp_err_to_name(te));
        g_tmr = NULL;
    } else {
        te = esp_timer_start_periodic(g_tmr, BJ_TIMER_PERIOD_US);
        if (te != ESP_OK) {
            ESP_LOGW("bootjrnl", "timer start failed: %s", esp_err_to_name(te));
            esp_timer_delete(g_tmr);
            g_tmr = NULL;
        }
    }

    BaseType_t rt = xTaskCreate(bj_task_fn, "bj_task", BJ_TASK_STACK, NULL, BJ_TASK_PRIO, &g_task);
    if (rt != pdPASS) {
        ESP_LOGW("bootjrnl", "task create failed");
        g_task = NULL;
    }

    g_ok = true;
}
/* ─────────────────────────── JSON ──────────────────────────────── */

static int bj_format(const bj_blob_t *tmp, uint64_t tatb, char *out, size_t cap)
{
    uint32_t up_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
    uint64_t total_live = tatb + (uint64_t)up_s;
    uint32_t count = tmp->hdr.count;
    if (count > BJ_N) count = BJ_N;

    size_t off = 0;
    int r;

    r = bj_sn(out, cap, off, "{\"boots\":%" PRIu32 ",\"total_s\":%" PRIu64 ",\"entries\":[",
              tmp->hdr.boots, total_live);
    if (r < 0) return -1;
    off = (size_t)r;

    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx;
        if (count > 0) {
            idx = (tmp->hdr.head + BJ_N - i - 1u) % BJ_N;
        } else {
            break;
        }
        const bj_entry_t *en = &tmp->e[idx];

        /* live uptime for the newest entry (i==0) */
        uint32_t run_s = en->run_s;
        if (i == 0) run_s = up_s;

        if (i > 0) {
            r = bj_sn(out, cap, off, ",");
            if (r < 0) return -1;
            off = (size_t)r;
        }

        r = bj_sn(out, cap, off, "{\"boot\":%" PRIu32 ",\"start\":%" PRId64
                  ",\"run_s\":%" PRIu32
                  ",\"reason\":\"",
                  en->boot_no, en->start_unix, run_s);
        if (r < 0) return -1;
        off = (size_t)r;

        r = bj_sn(out, cap, off, "%s", bj_reason_str(en->reset_reason));
        if (r < 0) return -1;
        off = (size_t)r;

        r = bj_sn(out, cap, off, "\",\"reason_code\":%u", (unsigned)en->reset_reason);
        if (r < 0) return -1;
        off = (size_t)r;

        r = bj_sn(out, cap, off, ",\"fw\":");
        if (r < 0) return -1;
        off = (size_t)r;

        r = bj_sn_fw(out, cap, off, en->fw);
        if (r < 0) return -1;
        off = (size_t)r;

        r = bj_sn(out, cap, off, "}");
        if (r < 0) return -1;
        off = (size_t)r;
    }

    return bj_sn(out, cap, off, "]}");
}

int boot_journal_json(char *out, size_t cap)
{
    if (!g_ok) {
        int z = snprintf(out, cap, "{\"boots\":0,\"total_s\":0,\"entries\":[]}");
        if (z < 0 || (size_t)z >= cap)
            return -1;
        return z;
    }

    /* The HTTP handler answers 500 on this path. */
    bj_blob_t *tmp = heap_caps_malloc(sizeof(*tmp), MALLOC_CAP_SPIRAM);
    if (!tmp)
        return -1;

    xSemaphoreTake(g_mtx, portMAX_DELAY);
    *tmp = g_st;
    uint64_t tatb = g_total_at_boot;
    xSemaphoreGive(g_mtx);

    int n = bj_format(tmp, tatb, out, cap);
    heap_caps_free(tmp);
    return n;
}
