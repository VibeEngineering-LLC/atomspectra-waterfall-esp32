#include "atomspectra.h"
#include "esp_app_desc.h"
#include "calib_autoread.h"  // #AWF-12b F2: calib_is_missing — единый признак "задана"
#include "spectrogram.h"
#include "web_waterfall.h"
#include "web_util.h"
#include "wf_offload.h"   // #REC-11-A2: конфиг/статус автономной выгрузки
#include "http_io_gate.h" // #PERF-2: HEAVY lane for segment/window/export
#include "http_gate_budget.h" // P-009 (sweep-A): единый бюджет ожидания HEAVY-слота
#include "calib_export.h"     // R7 (sweep-A): признак «калибровка есть» в файловых выводах
#include "wf_export_plan.h"   // #FW-19 (sweep-A): экспорт n42 полной истории (host-pure)
#include "wf_write_plan.h"    // WF_STATUS_BUF
#include "wf_v6_plan.h"       // ASWF v6: строка/шапка/трейлер, export
#include "wf_v7_read.h"
#include "wf_history.h"   /* 1.2.44: /api/waterfall/history — flash rows older than the RAM ring */
#include "wf_seg_pin.h"       // #REC-12 (sweep-A): WF_PIN_NONE для pull-пина h_segment
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <stdint.h>   // F1: intptr_t в choke point reg()/wf_activity_trampoline
#include <assert.h>   // N4: рантайм-защёлка на переполнение таблицы трамплина
#include <unistd.h>      // close() для web_waterfall_on_close()
#include "wf_seg_info.h"   // 1.2.45: конец/длительность строки — одно правило с листингом
#include "wf_seg_list.h"   // 1.2.45: строка листинга /segments
#include <dirent.h>      // #REC-11-A1: листинг /storage/wf для /segments
#include <sys/stat.h>    // #REC-11-A1: размер файла сегмента (stat)

static const char *TAG = "wf_web";

#define WF_WS_MAX        4
#define WS_INFLIGHT_MAX  4   // P2-3: лимит несброшенных кадров на клиента; LK-09 (1.2.30): 8 → 4 (меньше очереди у медленного клиента)
// #PERF-2 / P-009 (sweep-A): сколько ждать HEAVY-слот, прежде чем отдать 503.
// Прежние 250 мс исходили из «держатель — автосейв, десяток миллисекунд»; это неверно:
// разовый автосейв / снимок-бэкап / base.bin держат слот ~0,6–0,7 с (fwrite 33 КиБ
// ~0,45 с + fopen/unlink/rename), и GET сегмента получал 503 при неработавшем кольце.
// Другой HTTP-запрос держателем быть не может — httpd однозадачный. Значение и
// обоснование — http_gate_budget.h (2000 мс, ниже сокетного таймаута httpd 3 с).
#define WF_SEGMENT_GATE_WAIT_MS HTTP_GATE_WAIT_MS
/* #FW-65: Clear unlinks many ~1 MiB files under FSLOCK; тот же класс ожидания —
 * тот же бюджет (было 250 мс «длиннее, чем у GET», фактически равно ему). */
#define WF_CLEAR_GATE_WAIT_MS   HTTP_GATE_WAIT_MS

static httpd_handle_t s_server;
static int            s_ws_fds[WF_WS_MAX];
// P2-3/P3-3: s_ws_fds трогают httpd-таск (ws_add/ws_del) и таск-продьюсер
// (wf_broadcast/ws_async_send). Мьютекс закрывает гонку реестра; s_ws_inflight
// считает кадры, поставленные в очередь httpd_queue_work но ещё не отданные, —
// при переполнении кадр дропается (back-pressure вместо роста кучи).
static int               s_ws_inflight[WF_WS_MAX];
static SemaphoreHandle_t s_ws_mutex = NULL;
#define WS_LOCK()   do { if (s_ws_mutex) xSemaphoreTake(s_ws_mutex, portMAX_DELAY); } while (0)
#define WS_UNLOCK() do { if (s_ws_mutex) xSemaphoreGive(s_ws_mutex); } while (0)

/* ---- WS client registry + async broadcast ---- */

static void ws_del_locked(int fd)
{
    for (int i = 0; i < WF_WS_MAX; i++)
        if (s_ws_fds[i] == fd) { s_ws_fds[i] = 0; s_ws_inflight[i] = 0; }
}

static void ws_add(int fd)
{
    // #UI-15 P0a: при отсутствии свободного слота — выталкиваем слот 0 (LRU),
    // иначе зомби после F5 копились и водопад «глох» на новых клиентах.
    WS_LOCK();
    for (int i = 0; i < WF_WS_MAX; i++) if (s_ws_fds[i] == fd) { WS_UNLOCK(); return; }
    int slot = -1;
    for (int i = 0; i < WF_WS_MAX; i++) if (s_ws_fds[i] <= 0) { slot = i; break; }
    if (slot < 0) { ESP_LOGW(TAG, "ws_add: evict fd=%d for fd=%d", s_ws_fds[0], fd); slot = 0; }
    s_ws_fds[slot] = fd; s_ws_inflight[slot] = 0;
    WS_UNLOCK();
}

static void ws_del(int fd)
{
    WS_LOCK();
    ws_del_locked(fd);
    WS_UNLOCK();
}

/* #UI-15 P0: httpd close_fn — единственный надёжный сигнал «сокет закрыт».
   Без него s_ws_fds[] копит зомби fd (RST/FIN при F5 не доходят как
   HTTPD_WS_TYPE_CLOSE) и водопад глохнет после 4 F5. */
void web_waterfall_on_close(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    ws_del(sockfd);
    close(sockfd);   // обязательно: при заданном close_fn httpd сам не закрывает
}

typedef struct { int fd; size_t len; uint8_t buf[]; } ws_send_t;

static void ws_async_send(void *arg)
{
    ws_send_t *a = arg;
    // LK-09 (1.2.30): после первого сбоя клиент удалён из реестра, но в очереди httpd могли остаться его кадры (до
    // WS_INFLIGHT_MAX); каждый такой кадр блокировал бы веб-сервер на сокетный таймаут (3 с). Отброшенному клиенту не шлём.
    bool alive = false;
    WS_LOCK();
    for (int i = 0; i < WF_WS_MAX; i++) if (s_ws_fds[i] == a->fd) { alive = true; break; }
    WS_UNLOCK();
    if (!alive) { free(a); return; }
    httpd_ws_frame_t fr = { 0 };
    fr.type    = HTTPD_WS_TYPE_BINARY;
    fr.payload = a->buf;
    fr.len     = a->len;
    esp_err_t r = httpd_ws_send_frame_async(s_server, a->fd, &fr);
    WS_LOCK();
    for (int i = 0; i < WF_WS_MAX; i++)
        if (s_ws_fds[i] == a->fd) { if (s_ws_inflight[i] > 0) s_ws_inflight[i]--; break; }
    if (r != ESP_OK) ws_del_locked(a->fd);
    WS_UNLOCK();
    free(a);
}

static void wf_broadcast(const uint16_t *row, size_t bytes, uint32_t idx)
{
    (void)idx;
    WS_LOCK();
    for (int i = 0; i < WF_WS_MAX; i++) {
        int fd = s_ws_fds[i];
        if (fd <= 0) continue;
        if (s_ws_inflight[i] >= WS_INFLIGHT_MAX) continue;   // back-pressure: дроп кадра
        ws_send_t *a = heap_caps_malloc(sizeof(ws_send_t) + bytes, MALLOC_CAP_SPIRAM);
        if (!a) continue;
        a->fd  = fd;
        a->len = bytes;
        memcpy(a->buf, row, bytes);
        if (httpd_queue_work(s_server, ws_async_send, a) != ESP_OK) free(a);
        else s_ws_inflight[i]++;
    }
    WS_UNLOCK();
}

static int append_calib_json(char *buf, int off, int cap)
{
    spectrum_data_t *sp = malloc(sizeof(*sp));
    if (!sp) return off;
    spectrum_get_snapshot(sp);
    if (sp->serial_number[0])
        off += snprintf(buf + off, cap - off, ",\"serial\":\"%s\"", sp->serial_number);
    if (sp->calib_valid) {
        off += snprintf(buf + off, cap - off, ",\"calibration\":[");
        for (int i = 0; i <= sp->calib_order; i++)
            off += snprintf(buf + off, cap - off, "%s%.15g", i ? "," : "", sp->calibration[i]);
        off += snprintf(buf + off, cap - off, "]");
    }
    // #AWF-12b F2 (release-gate-1.2.28-code.md): тот же признак, что
    // web_server.c /api/device и spectrum_http_cache.c — waterfall.html
    // решает по нему, рисовать ли ось в кэВ (drawAxis).
    off += snprintf(buf + off, cap - off, ",\"calib_set\":%s",
        calib_is_missing(sp->calibration, CALIB_COEFFS, sp->calib_valid) ? "false" : "true");
    free(sp);
    return off;
}

static esp_err_t h_status(httpd_req_t *req)
{
    wf_status_t s;
    spectrogram_get_status(&s);
    char buf[WF_STATUS_BUF + 192];
    int n = snprintf(buf, sizeof(buf),
        "{\"recording\":%s,\"persist\":%s,\"flash_full\":%s,\"ready\":%s,"
        "\"interval_sec\":%" PRIu32 ",\"ring_capacity\":%" PRIu32 ",\"ring_count\":%" PRIu32 ","
        "\"total_rows\":%" PRIu32 ",\"flash_rows\":%" PRIu32 ","
        // #FW-57: seg_lost (реальная потеря) и seg_evicted (безопасное вытеснение кольцом)
        // разведены. seg_dropped СОХРАНЁН как deprecated-алиас seg_lost: поле публичное,
        // его читают внешний приёмник и наши скрипты — переименование без алиаса сломало бы
        // их молча. Алиас = seg_lost (тревожная метрика), НЕ сумма: клиент, следивший за
        // "что-то потерялось", должен и дальше видеть именно потери, а не штатную ротацию.
        "\"seg_count\":%" PRIu32 ",\"seg_lost\":%" PRIu32 ",\"seg_evicted\":%" PRIu32 ","
        "\"seg_dropped\":%" PRIu32 ","
        "\"started_at\":%ld,\"elapsed_sec\":%" PRIu32 ","
        "\"status_ver\":6,\"rec_session\":%" PRIu32 ",\"row_seq_next\":%" PRIu32 ",\"rows_lost\":%" PRIu32 ",\"seg_open_fail\":%" PRIu32 ","
        "\"fin_err\":%" PRIu32 ",\"sat_rows\":%" PRIu32 ",\"sat_lost\":%" PRIu32 ",\"tail_lost\":%" PRIu32 ","
        "\"resync_no_row\":%" PRIu32 ",\"seg_evicted_delivered\":%" PRIu32 ",\"cleared_segs\":%" PRIu32 ","
        "\"write_last_us\":%" PRIu64 ",\"write_mean_us\":%" PRIu64 ",\"write_max_us\":%" PRIu64 ","
        "\"phase_us\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "],"
        "\"phase_max_us\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "],"
        "\"write_errors\":%" PRIu32 ",\"fsync_errors\":%" PRIu32 ",\"unclosed_at_start\":%" PRIu32 ","
        "\"recover_state\":\"%s\",\"recover_from_s\":%" PRIu32 ",\"recover_to_s\":%" PRIu32 ","
        "\"recover_dur_s\":%" PRIu32 ",\"recover_counts\":%" PRIu32 ","
        "\"channels\":%d}",
        s.recording ? "true" : "false", s.persist ? "true" : "false",
        s.flash_full ? "true" : "false", s.ready ? "true" : "false",
        s.interval_sec, s.ring_capacity, s.ring_count,
        s.total_rows, s.flash_rows,
        s.seg_count, s.seg_lost, s.seg_evicted,      /* #FW-57 */
        s.seg_lost,                                  /* deprecated alias */
        (long)s.started_at, s.elapsed_sec,
        s.rec_session, s.total_rows, s.rows_lost, s.seg_open_fail,
        s.fin_err, s.sat_rows, s.sat_lost, s.tail_lost,
        s.resync_no_row, s.seg_evicted_delivered, s.cleared_segs,
        s.write_last_us, s.write_mean_us, s.write_max_us,
        s.phase_us[0], s.phase_us[1], s.phase_us[2], s.phase_us[3], s.phase_us[4],
        s.phase_max_us[0], s.phase_max_us[1], s.phase_max_us[2], s.phase_max_us[3], s.phase_max_us[4],
        s.write_errors, s.fsync_errors, s.unclosed_at_start,
        s.recovery.state ? s.recovery.state : "none", s.recovery.from_s, s.recovery.to_s,
        s.recovery.dur_s, s.recovery.counts,
        WF_CHANNELS);
    if (n < 0 || n >= (int)sizeof(buf)) {   // ASWF v6: усечённый JSON не отдаём
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "status too long");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, buf, n);
    return ESP_OK;
}
static esp_err_t h_start(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    int r = spectrogram_start();
    /* Водопад должен работать НЕЗАВИСИМО от набора спектра: по Старту сами
       запускаем набор MCA на приборе (-sta — прибор стримит спектр раз в
       секунду). Без этого гистограмма не обновляется и строки водопада
       нулевые (см. PROTOCOL.md, раздел «MCA — управление набором спектра»). */
    if (r == 0) {
        int tx = usb_host_send_text_command("-sta");
        ESP_LOGI(TAG, "waterfall start -> -sta sent to analyzer (rc=%d)", tx);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, r == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
    return ESP_OK;
}

static esp_err_t h_stop(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    spectrogram_stop();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t h_clear(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    if (!http_io_gate_enter_wait_or_503(req, WF_CLEAR_GATE_WAIT_MS)) return ESP_OK;
    int r = spectrogram_clear();
    http_io_gate_leave();
    httpd_resp_set_type(req, "application/json");
    if (r == 0)
        httpd_resp_sendstr(req, "{\"ok\":true}");
    else if (r == -1)
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"recording\"}");
    else
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"delete\"}");
    return ESP_OK;
}

static esp_err_t h_config(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    char body[256] = { 0 };
    int rl = httpd_req_recv(req, body, sizeof(body) - 1);
    if (rl <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty"); return ESP_FAIL; }
    body[rl] = 0;
    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json"); return ESP_FAIL; }
    cJSON *iv = cJSON_GetObjectItem(root, "interval");
    if (cJSON_IsNumber(iv)) spectrogram_set_interval((uint32_t)iv->valuedouble);
    cJSON *ps = cJSON_GetObjectItem(root, "persist");
    if (cJSON_IsBool(ps)) spectrogram_set_persist(cJSON_IsTrue(ps));
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* GET /api/waterfall/window -> binary:
   "ASWW"(4) channels(u32 LE) rows(u32) first_index(u32) interval(u32) payload */
/* emit-колбэк: отдаёт одну строку окна chunked-кусками <= 8 КБ. */
static bool wf_window_emit(void *ctx, const uint16_t *row, size_t bytes)
{
    httpd_req_t *req = (httpd_req_t *)ctx;
    const char *p = (const char *)row;
    size_t off = 0;
    while (off < bytes) {
        size_t c = bytes - off; if (c > 8192) c = 8192;
        if (httpd_resp_send_chunk(req, p + off, c) != ESP_OK) return false;
        off += c;
    }
    return true;
}

static esp_err_t h_window(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;   // S-01 (1.2.30): тяжёлый GET (до 4 МБ) — токен обязателен
    if (!http_io_gate_enter_or_503(req)) return ESP_OK;
    /* Потоковая отдача всего кольца (до 256 строк) через единственный 16-КБ
       bounce-буфер: НЕ держим второй 4-МБ буфер в PSRAM рядом с ring → нет
       OOM/HTTP 500. rows берём снимком ring_count; ring_count монотонно растёт
       до заполнения, поэтому стрим отдаст ровно столько строк, сколько в шапке. */
    wf_status_t s;
    spectrogram_get_status(&s);
    uint16_t *bounce = heap_caps_malloc(WF_ROW_BYTES, MALLOC_CAP_SPIRAM);
    if (!bounce) {
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    uint32_t rows = s.ring_count;
    // P-01 (1.2.30): ?rows=N — только последние N строк (страница не качает всё кольцо, до 4 МБ, на каждый вход)
    char q[32], qv[12];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "rows", qv, sizeof(qv)) == ESP_OK) {
        uint32_t want = (uint32_t)strtoul(qv, NULL, 10);
        if (want >= 1 && want < rows) rows = want;
    }
    uint32_t first = (rows <= s.total_rows) ? (s.total_rows - rows) : 0;
    uint8_t pre[20];
    memcpy(pre, "ASWW", 4);
    uint32_t ch = WF_CHANNELS, iv = s.interval_sec;
    memcpy(pre + 4,  &ch,    4);
    memcpy(pre + 8,  &rows,  4);
    memcpy(pre + 12, &first, 4);
    memcpy(pre + 16, &iv,    4);

    httpd_resp_set_type(req, "application/octet-stream");
    if (httpd_resp_send_chunk(req, (char *)pre, 20) != ESP_OK) {
        heap_caps_free(bounce);
        http_io_gate_leave();
        return ESP_FAIL;
    }
    spectrogram_stream_window(bounce, rows, NULL, wf_window_emit, req);
    httpd_resp_send_chunk(req, NULL, 0);
    heap_caps_free(bounce);
    http_io_gate_leave();
    return ESP_OK;
}

/* ---- v3: GET /api/waterfall/export.aswf — кольцо PSRAM в бинарном ASWF v3 ---- */

// #INT-1: аккумулятивный CRC32 (zlib-совместимый, poly 0xEDB88320), тот же алгоритм,
// что spectrogram.c crc32_upd (путь сегмента). Дублирован намеренно (стандарт, не
// расходится) чтобы не тянуть spectrogram-static наружу. Старт 0xFFFFFFFF, финал ^= 0xFFFFFFFF — у вызывающего.
/* GET /api/waterfall/export.aswf[?rows=N] -> ASWF v6 kind=export: строки кольца PSRAM по глобальному индексу, без baseline, с трейлером. */
static esp_err_t h_export_aswf(httpd_req_t *req)
{
    if (!http_io_gate_enter_or_503(req)) return ESP_OK;

    wf_status_t s;
    uint32_t epoch = 0;
    spectrogram_export_snapshot(NULL, 0, NULL, 0, &s, &epoch);
    if (s.ring_count == 0) {
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no waterfall data");
        return ESP_FAIL;
    }

    uint32_t rows = s.ring_count;
    char q[32], qv[12];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "rows", qv, sizeof(qv)) == ESP_OK) {
        int want = atoi(qv);
        if (want >= 1 && (uint32_t)want < rows) rows = (uint32_t)want;
    }
    uint32_t g_first = s.total_rows - rows;

    spectrum_data_t *sp = calloc(1, sizeof(spectrum_data_t));
    if (sp) spectrum_get_snapshot(sp);
    uint16_t *row  = heap_caps_malloc(WF_ROW_BYTES, MALLOC_CAP_SPIRAM);
    char     *hbuf = malloc(ASWF6_HDR_RESERVE);
    if (!row || !hbuf) {
        if (row)  heap_caps_free(row);
        if (hbuf) free(hbuf);
        if (sp)   free(sp);
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    aswf6_hdr_t h = {0};
    h.is_segment   = false;
    h.interval_sec = s.interval_sec;
    h.rec_session  = s.rec_session;
    wf_row_info_t info;
    if (spectrogram_copy_ring_row_ex(g_first, epoch, (uint16_t *)row, &info) &&
        info.ts > info.dur)
        h.started_at = (long)(info.ts - info.dur);
    else
        h.started_at = 0;
    if (sp && sp->serial_number[0])
        h.serial = sp->serial_number;
    if (calib_export_present(sp)) {
        h.calibration = sp->calibration;
        h.calib_n     = sp->calib_order + 1;
    }
    uint32_t hcrc;
    if (!aswf6_hdr_build(hbuf, &h, &hcrc)) {
        heap_caps_free(row);
        free(hbuf);
        if (sp) free(sp);
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "header");
        return ESP_FAIL;
    }

    uint8_t magic[8] = {'A','S','W','F', 0x00, 0x10, 0x00, 0x00};
    char wf_name[48], wf_disp[80];
    web_build_export_name(wf_name, sizeof(wf_name), "waterfall.aswf");
    snprintf(wf_disp, sizeof(wf_disp), "attachment; filename=\"%s\"", wf_name);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", wf_disp);
    bool ok = httpd_resp_send_chunk(req, (const char *)magic, 8) == ESP_OK
          && httpd_resp_send_chunk(req, hbuf, ASWF6_HDR_RESERVE) == ESP_OK;

    wf6_export_t     ex = {0};
    aswf6_trailer_t  t  = {0};
    uint8_t          tail[ASWF6_ROW_TAIL];
    float            nanv = __builtin_nanf("");

    for (uint32_t g = g_first; ok && g < s.total_rows; g++) {
        wf_row_info_t info = {0};
        bool copied = spectrogram_copy_ring_row_ex(g, epoch, (uint16_t *)row, &info);
        uint16_t flags = info.flags;
        if (!wf6_export_step(&ex, copied, &flags)) continue;

        float dose = info.dose;   // то же значение, что записано в сегмент (считается один раз при захвате строки)
        aswf6_row_t r = {0};
        r.duration     = info.dur;
        r.timestamp    = info.ts;
        r.latitude     = nanv;
        r.longitude    = nanv;
        r.dose_rate    = dose;
        r.temperature  = info.temp;
        r.rec_session  = s.rec_session;
        r.row_seq      = g;
        r.row_flags    = flags;
        r.sat_ch       = info.sat_ch;
        r.sat_lost     = info.sat_lost;
        aswf6_row_tail(tail, (const uint8_t *)row, &r);

        ok = httpd_resp_send_chunk(req, (const char *)row, WF_ROW_BYTES) == ESP_OK
          && httpd_resp_send_chunk(req, (const char *)tail, ASWF6_ROW_TAIL) == ESP_OK;

        if (t.rows == 0) t.row_seq_first = g;
        t.row_seq_last = g;
        t.rows++;
        if (flags & ASWF6_F_SAT) t.sat_rows++;
        t.sat_lost_total = wf6_sat_add(t.sat_lost_total, info.sat_lost);
    }

    if (ok) {
        t.rec_session  = s.rec_session;
        t.hdr_crc32    = hcrc;
        t.rows_lost_in = ex.lost_in;
        time_t now = time(NULL);
        t.saved_at = now >= 1700000000 ? (uint32_t)now : 0;
        uint8_t tb[ASWF6_TRAILER];
        aswf6_trailer_pack(tb, &t);
        ok = httpd_resp_send_chunk(req, (const char *)tb, ASWF6_TRAILER) == ESP_OK
          && httpd_resp_send_chunk(req, NULL, 0) == ESP_OK;
    }

    heap_caps_free(row);
    free(hbuf);
    if (sp) free(sp);
    http_io_gate_leave();
    return ok ? ESP_OK : ESP_FAIL;
}
#include "wf_aggregate.h"
typedef struct { wf_agg_t agg; httpd_req_t *req; bool head_sent; bool fail; uint32_t planned; uint16_t *packed; } wf_hist_ctx_t;

/* Pin a segment for reading; returns true on success. */
static bool hist_pin(void *ctx, uint32_t idx) {
    (void)ctx;
    return spectrogram_seg_pin_read(idx);
}

/* Release a previously pinned segment. */
static void hist_unpin(void *ctx, uint32_t idx) {
    (void)ctx;
    spectrogram_seg_unpin_read(idx);
}

/* Emit one record: 16-byte LE header + row payload. */
static bool hist_emit(void *ctx, const wf_v7_record_t *rec, const uint16_t *row) {
    wf_hist_ctx_t *c = (wf_hist_ctx_t *)ctx;
    httpd_req_t *req = c->req;

    /* Build 16-byte little-endian record header */
    uint8_t h[16];
    uint32_t end_sec = wf_seg_end_sec(rec->end_ticks);   /* 1.2.45: the same rule as the record list */
    uint32_t dur_sec = wf_seg_dur_sec(rec->duration_us);

    uint32_t session = rec->session;
    uint32_t seq     = rec->seq;
    memcpy(&h[0],  &end_sec, 4);
    memcpy(&h[4],  &dur_sec, 4);
    memcpy(&h[8],  &session, 4);
    memcpy(&h[12], &seq,     4);

    // ASWS opt-in: unchanged row metadata, LE pair count, then channel/value pairs.
    // A dense row uses 0xffff and the original 8192 uint16_t values.
    if(c->packed){
        uint16_t *p=c->packed;
        if (c->agg.span) {
            memcpy(p,&c->agg.count,4);
            p += 2;
        }
        memcpy(p,h,16);
        unsigned n=0;
        for(unsigned i=0;i<WF_CHANNELS;i++){
            if(!row[i])continue;
            if(n==WF_CHANNELS/2){n=UINT16_MAX;break;}
            p[9+2*n]=i;p[10+2*n]=row[i];n++;
        }
        p[8]=n;
        size_t bytes=18;
        if(n==UINT16_MAX){memcpy(p+9,row,WF_ROW_BYTES);bytes+=WF_ROW_BYTES;}
        else bytes+=4*n;
        if (c->agg.span) bytes += 4;
        if(httpd_resp_send_chunk(req,(char *)c->packed,bytes)!=ESP_OK)c->fail=true;
        return !c->fail;
    }
    if (httpd_resp_send_chunk(req, (const char *)h, sizeof(h)) != ESP_OK) {
        c->fail = true;
        return false;
    }

    /* Send row bytes in chunks of at most 8192 */
    const uint8_t *rb = (const uint8_t *)row;
    uint32_t off = 0;
    while (off < WF_ROW_BYTES) {
        uint32_t len = (WF_ROW_BYTES - off > 8192u) ? 8192u : (WF_ROW_BYTES - off);
        if (httpd_resp_send_chunk(req, (const char *)&rb[off], len) != ESP_OK) {
            c->fail = true;
            return false;
        }
        off += len;
    }
    return true;
}

static bool hist_flush(wf_hist_ctx_t *c)
{
    if (!c->agg.count) return true;
    if (!hist_emit(c,&c->agg.packet,c->agg.sum)) return false;
    c->agg.count = 0;
    return true;
}

static bool hist_collect(void *ctx, const wf_v7_record_t *rec, const uint16_t *row)
{
    wf_hist_ctx_t *c = ctx;
    if (wf_agg_split(&c->agg,rec,row,WF_CHANNELS) && !hist_flush(c)) return false;
    wf_agg_push(&c->agg,rec,row,WF_CHANNELS);
    return true;
}

/* HTTP handler: streams history rows in binary format. */
static esp_err_t h_history(httpd_req_t *req) {
    /* 1. CSRF guard */
    if (!web_csrf_check(req)) return ESP_FAIL;

    /* 2. Parse "rows" query param; default 256, clamp 1..256 */
    uint32_t want = 256;
    bool pack=false;
    bool seg_mode = false;          /* 1.2.45: ?seg=<idx>&skip=<k>: rows of ONE segment (record view) */
    uint32_t seg_idx = 0, seg_skip = 0, seg_every = 1;   /* every=<n>: every n-th row (audit F5) */
    char qs[128];
    uint32_t span=0, origin=0, step=0;
    if (httpd_req_get_url_query_len(req)>=sizeof(qs))
        return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"query too long");
    if (httpd_req_get_url_query_str(req, qs, sizeof(qs)) == ESP_OK) {
        char qv[12];
        if (httpd_query_key_value(qs, "rows", qv, sizeof(qv)) == ESP_OK) {
            want = strtoul(qv, NULL, 10);
            if (want < 1)   want = 1;
            if (want > 256) want = 256;
        }
        pack=httpd_query_key_value(qs,"pack",qv,sizeof(qv))==ESP_OK && !strcmp(qv,"1");
        if (httpd_query_key_value(qs, "seg", qv, sizeof(qv)) == ESP_OK) {
            seg_mode = true;
            seg_idx = strtoul(qv, NULL, 10);
        }
        if (httpd_query_key_value(qs, "skip", qv, sizeof(qv)) == ESP_OK)
            seg_skip = strtoul(qv, NULL, 10);
        if (httpd_query_key_value(qs, "every", qv, sizeof(qv)) == ESP_OK)
            seg_every = strtoul(qv, NULL, 10);
        if (httpd_query_key_value(qs,"agg",qv,sizeof(qv))==ESP_OK) {
            span=strtoul(qv,NULL,10);
            if (httpd_query_key_value(qs,"origin",qv,sizeof(qv))==ESP_OK)
                origin=strtoul(qv,NULL,10);
            if (httpd_query_key_value(qs,"step",qv,sizeof(qv))==ESP_OK)
                step=strtoul(qv,NULL,10);
            if (!pack || !seg_mode || seg_every!=1 || !step || span<step || span>604800)
                return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"invalid aggregation");
            /* Retain the sd6 response bound unless the viewer opts in. */
            bool wide = httpd_query_key_value(qs,"wide",qv,sizeof(qv))==ESP_OK && !strcmp(qv,"1");
            if ((!wide || span / step < 4) && want > 128) want = 128;
        }
    }
    /* 3. "rows" is already the flash-row count the page still needs (it asks 256 minus
     * the rows /window gave it); ring rows are excluded below by skip_ring, so they are
     * not subtracted here a second time (release gate P2-1). */
    wf_status_t s;
    spectrogram_get_status(&s);

    /* 4. Acquire IO gate */
    if (!http_io_gate_enter_or_503(req)) return ESP_OK;

    /* 5. Allocate working buffers (PSRAM first, heap fallback) */
    wf_seg_reg_t *reg  = heap_caps_malloc(sizeof(wf_seg_reg_t) * WF_SEG_REG_MAX, MALLOC_CAP_SPIRAM);
    if (!reg) reg = malloc(sizeof(wf_seg_reg_t) * WF_SEG_REG_MAX);

    wf_hist_seg_t *segs = NULL;
    if (reg) {
        segs = heap_caps_malloc(sizeof(wf_hist_seg_t) * WF_SEG_REG_MAX, MALLOC_CAP_SPIRAM);
        if (!segs) segs = malloc(sizeof(wf_hist_seg_t) * WF_SEG_REG_MAX);
    }

    uint16_t *buf = NULL;
    if (reg && segs) {
        buf = heap_caps_malloc(WF_ROW_BYTES, MALLOC_CAP_SPIRAM);
        if (!buf) buf = malloc(WF_ROW_BYTES);
    }

    uint16_t *hw = NULL;   /* P2-5: wf_hist_run work arrays off the wf_dl stack */
    if (buf) {
        hw = heap_caps_malloc(WF_HIST_WORK_N * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (!hw) hw = malloc(WF_HIST_WORK_N * sizeof(uint16_t));
    }

    if (!reg || !segs || !buf || !hw) {
        if (hw)   heap_caps_free(hw);
        if (reg)  heap_caps_free(reg);
        if (segs) heap_caps_free(segs);
        if (buf)  heap_caps_free(buf);
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    /* 6. Snapshot segment registry */
    int n = spectrogram_seg_registry_snapshot(reg, WF_SEG_REG_MAX);
    if (n < 0) n = 0;
    for (int i = 0; i < n; i++) {
        segs[i].idx    = reg[i].idx;
        segs[i].format = reg[i].format;
    }

    /* 7. Fill the history request descriptor */
    wf_hist_ctx_t c = { .req = req, .head_sent = false, .fail = false, .planned = want };
    uint32_t ring_first = (s.ring_count <= s.total_rows) ? (s.total_rows - s.ring_count) : 0u;

    wf_hist_req_t q = {0};
    q.dir        = spectrogram_seg_dir();
    q.channels   = WF_CHANNELS;
    q.want       = want;
    q.skip_ring  = (s.ring_count > 0);
    q.cur_session = s.rec_session;
    q.ring_first = ring_first;
    q.buf      = buf;
    q.work     = hw;
    q.pin      = hist_pin;
    q.unpin    = hist_unpin;
    q.emit     = span ? hist_collect : hist_emit;
    q.ctx      = &c;

    /* 8. Set content type and send the 12-byte file header before any record */
    httpd_resp_set_type(req, "application/octet-stream");

    uint8_t hdr[12];
    if(pack && seg_mode)c.packed=heap_caps_malloc(WF_ROW_BYTES+22,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (span) {
        c.agg.span=span;
        c.agg.origin=origin;
        c.agg.step=step;
        c.agg.sum=heap_caps_malloc(WF_ROW_BYTES,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if (!c.agg.sum || !c.packed) {
            httpd_resp_set_status(req,"503 Service Unavailable");
            httpd_resp_sendstr(req,"aggregation memory");
            c.fail=true;
            goto cleanup_history;
        }
    }
    memcpy(&hdr[0], span?"ASWA":c.packed?"ASWS":"ASWH", 4);
    uint32_t ch = WF_CHANNELS;
    uint32_t planned = want; /* upper bound; client counts records by body length */
    memcpy(&hdr[4], &ch, 4);
    memcpy(&hdr[8], &planned, 4);

    if (httpd_resp_send_chunk(req, (const char *)hdr, sizeof(hdr)) != ESP_OK) {
        c.fail=true;
        goto cleanup_history;
    }
    c.head_sent = true;

    /* 9. Stream records (skip entirely if nothing to read) */
    if (want > 0) {
        if (seg_mode) {
            q.skip_ring = false;   /* a record shows every row of its segments, ring rows included */
            wf_hist_seg(&q, seg_idx, seg_skip, seg_every);
            if (span && !c.fail) hist_flush(&c);
        } else {
            wf_hist_run(&q, segs, (uint32_t)n, NULL);
        }

    }

cleanup_history:
    heap_caps_free(c.agg.sum);
    /* 10. Cleanup and terminate chunked response */
    heap_caps_free(c.packed);
    heap_caps_free(reg);
    heap_caps_free(segs);
    heap_caps_free(buf);
    heap_caps_free(hw);
    http_io_gate_leave();

    if (!c.fail) {
        httpd_resp_send_chunk(req, NULL, 0); /* zero-length chunk = end of body */
    }

    return c.fail ? ESP_FAIL : ESP_OK;
}
#define WF_N42_ACC 8192
#define WF_N42_ROWBUF (WF_ROW_BYTES + 128)

/* Эмитирует одно измерение в формате N42 XML */
static bool n42_emit_meas(httpd_req_t *req, char *acc, uint32_t id, int64_t start,
                          uint32_t dur, bool have_cal, const uint16_t *row)
{
    char date[96] = {0}, tbuf[40];
    struct tm tmv;
    time_t ts = (time_t)start;
    if (start != INT64_MIN && gmtime_r(&ts, &tmv) &&
        strftime(tbuf, sizeof(tbuf), "%Y-%m-%dT%H:%M:%SZ", &tmv))
        snprintf(date, sizeof(date), "    <StartDateTime>%s</StartDateTime>\n", tbuf);
    int n = snprintf(acc, WF_N42_ACC,
        "  <RadMeasurement id=\"m-%" PRIu32 "\">\n    <MeasurementClassCode>Foreground</MeasurementClassCode>\n%s    <RealTimeDuration>PT%" PRIu32 "S</RealTimeDuration>\n    <Spectrum id=\"m-%" PRIu32 "-s-1\" radDetectorInformationReference=\"det-1\"%s>\n      <LiveTimeDuration>PT%" PRIu32 "S</LiveTimeDuration>\n      <ChannelData compressionCode=\"CountedZeroes\">",
        id, date, dur, id, have_cal ? " energyCalibrationReference=\"ecal-1\"" : "", dur);
    if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) return false;
    int off = 0; bool first = true; uint32_t i = 0;
    while (i < WF_CHANNELS) {
        int wrote;
        if (row[i] == 0) {
            uint32_t z = 0;
            while (i < WF_CHANNELS && row[i] == 0) { z++; i++; }
            wrote = snprintf(acc + off, WF_N42_ACC - off, "%s0 %" PRIu32, first ? "" : " ", z);
        } else {
            wrote = snprintf(acc + off, WF_N42_ACC - off, "%s%u", first ? "" : " ", (unsigned)row[i]); i++;
        }
        off += wrote; first = false;
        if (off > WF_N42_ACC - 32) { if (httpd_resp_send_chunk(req, acc, off) != ESP_OK) return false; off = 0; }
    }
    if (off > 0) { if (httpd_resp_send_chunk(req, acc, off) != ESP_OK) return false; }
    n = snprintf(acc, WF_N42_ACC, "</ChannelData>\n    </Spectrum>\n  </RadMeasurement>\n");
    return httpd_resp_send_chunk(req, acc, n) == ESP_OK;
}

/* Контекст экспорта N42 */
typedef struct {
    httpd_req_t *req;
    char        *acc;
    uint8_t     *rowbuf;      /* WF_N42_ROWBUF bytes, PSRAM */
    char        *hdr;         /* WF_HDR_RESERVE + 1 bytes, PSRAM */
    bool         have_cal;
    uint32_t     id;          /* running RadMeasurement counter */
    uint32_t     def_interval;/* s.interval_sec — fallback when a segment header has no interval_sec */
    uint32_t     skipped;     /* segments/rows that disappeared before being read (logged at the end) */
} n42_exp_t;

static int n42_stream_v7(n42_exp_t *x, FILE *f, wf_v7_cursor_t *v7)
{
    for (;;) {
        if (!http_io_gate_enter_wait(HTTP_GATE_WAIT_MS)) return 0;
        wf_v7_record_t row;
        int rc = wf_v7_read_next(f, v7, (uint16_t *)x->rowbuf, WF_CHANNELS, &row);
        http_io_gate_leave();
        if (rc <= 0) {
            if (rc < 0) x->skipped++;
            return 1;
        }
        uint64_t sec = row.duration_us / 1000000u;
        uint32_t dur = sec > UINT32_MAX ? UINT32_MAX : (uint32_t)sec;
        int64_t start = row.end_ticks == INT64_MIN ? INT64_MIN :
                        row.end_ticks / 10000000 - (int64_t)dur;
        if (!n42_emit_meas(x->req, x->acc, x->id++, start, dur, false,
                           (const uint16_t *)x->rowbuf)) return 0;
    }
}

/* Поток одного сегмента с флеш-памяти */
static int n42_stream_segment(n42_exp_t *x, uint32_t idx)
{
    FILE *f = NULL;
    int res = 0; /* 0 = fatal, 1 = ok/skipped */
    bool gate = false;   /* HEAVY-слот держим мы — отпустить на любом выходе */

    if (!spectrogram_seg_pin_read(idx)) { x->skipped++; return 1; }

    char path[128]; snprintf(path, sizeof(path), "%.90s/seg_%05" PRIu32 ".aswf", spectrogram_seg_dir(), idx);

    if (!http_io_gate_enter_wait(HTTP_GATE_WAIT_MS)) {
        ESP_LOGW(TAG, "n42 export: HEAVY gate timeout, abort");
        res = 0; goto cleanup;
    }
    gate = true;

    struct stat sb;
    /* Файл исчез/нечитаем/не ASWF — пропуск сегмента (res=1, skipped++), не обрыв экспорта. */
    res = 1;
    if (stat(path, &sb) != 0) { x->skipped++; goto cleanup; }

    f = fopen(path, "rb");
    if (!f) { x->skipped++; goto cleanup; }

    uint8_t magic[4]; uint32_t hlen_le = 0;
    if (fread(magic, 1, 4, f) != 4) { x->skipped++; goto cleanup_close; }
    if (!memcmp(magic,"ASW7",4) || !memcmp(magic,"ASW8",4)) {
        wf_v7_cursor_t v7;
        if (!wf_v7_read_open(f, &v7) || v7.channels != WF_CHANNELS) {
            x->skipped++; goto cleanup_close;
        }
        http_io_gate_leave();
        gate = false;
        res = n42_stream_v7(x, f, &v7);
        goto cleanup_close;
    }
    if (memcmp(magic, "ASWF", 4)) { x->skipped++; goto cleanup_close; }
    uint8_t hl_bytes[4];
    if (fread(hl_bytes, 1, 4, f) != 4) { x->skipped++; goto cleanup_close; }
    hlen_le = (uint32_t)hl_bytes[0] | ((uint32_t)hl_bytes[1] << 8) | ((uint32_t)hl_bytes[2] << 16) | ((uint32_t)hl_bytes[3] << 24);

    if (hlen_le < 64 || hlen_le > WF_HDR_RESERVE) { x->skipped++; goto cleanup_close; }

    if (fread(x->hdr, 1, hlen_le, f) != hlen_le) { x->skipped++; goto cleanup_close; }
    x->hdr[hlen_le] = '\0';

    wf_seg_hdr_info_t info; wf_seg_hdr_parse(x->hdr, &info);
    long poff = wf_seg_payload_offset(info.version, hlen_le);
    uint32_t rows = wf_seg_rows_in((long)sb.st_size, poff, info.stride);

    if (fseek(f, poff, SEEK_SET) != 0) { x->skipped++; goto cleanup_close; }

    http_io_gate_leave();
    gate = false;   /* в сеть — только с отпущенным слотом */

    uint32_t iv = info.interval_sec ? info.interval_sec : x->def_interval;
    uint64_t cum = 0;

    for (uint32_t r = 0; r < rows; r++) {
        if (!http_io_gate_enter_wait(HTTP_GATE_WAIT_MS)) {
            ESP_LOGW(TAG, "n42 export: HEAVY gate timeout, abort");
            res = 0; goto cleanup_close;
        }

        size_t rd = fread(x->rowbuf, 1, info.stride, f);
        http_io_gate_leave();

        if (rd != info.stride) { x->skipped++; break; }

        uint32_t dur = wf_exp_eff_dur(wf_row_dur(x->rowbuf, info.stride), iv);
        int64_t start = wf_exp_row_start(wf_row_ts(x->rowbuf, info.version, info.stride), info.started_at, cum);
        cum += dur;

        if (!n42_emit_meas(x->req, x->acc, x->id++, start, dur, x->have_cal, (const uint16_t *)x->rowbuf)) {
            res = 0; goto cleanup_close;
        }
    }

    res = 1;

cleanup_close:
    if (f) fclose(f);
cleanup:
    if (gate) http_io_gate_leave();
    spectrogram_seg_unpin_read(idx);
    return res;
}

/* Поток строк из кольцевого буфера */
static bool n42_stream_ring(n42_exp_t *x, uint32_t a, uint32_t b, uint32_t r0, time_t base,
                            const uint16_t *durs, uint32_t ndurs, uint32_t epoch,
                            uint32_t *rg, uint64_t *rcum)
{
    while (*rg < a) {
        uint32_t idx = *rg - r0;
        uint16_t d = (idx < ndurs) ? durs[idx] : 0;
        *rcum += wf_exp_eff_dur(d, x->def_interval);
        (*rg)++;
    }

    for (uint32_t g = a; g < b; g++) {
        uint32_t idx = g - r0;
        uint16_t d = (idx < ndurs) ? durs[idx] : 0;
        uint32_t dur = wf_exp_eff_dur(d, x->def_interval);
        int64_t start = (int64_t)base + (int64_t)*rcum;

        if (spectrogram_copy_ring_row(g, epoch, (uint16_t *)x->rowbuf)) {
            if (!n42_emit_meas(x->req, x->acc, x->id++, start, dur, x->have_cal, (const uint16_t *)x->rowbuf)) {
                return false;
            }
        } else {
            x->skipped++;
        }

        *rcum += dur;
        *rg = g + 1;
    }

    return true;
}

/* GET /api/waterfall/export.n42[?ring=1] -> ANSI N42.42-2011 XML.
   #FW-19 (sweep-A): ПОЛНАЯ история, а не только кольцо PSRAM (256 строк):
   завершённые сегменты с flash (старые — по idx; текущей сессии — вперемешку с участками
   кольца по глобальному индексу строки, план wf_exp_plan) + строки, которых на flash ещё
   нет (открытый сегмент, не сброшенные писателем, набранные при persist=off) — из кольца.
   ?ring=1 — прежнее поведение (только кольцо). Каждая строка = <RadMeasurement> со
   спектром-дельтой, ChannelData — CountedZeroes (формат строки не менялся).
   Потоково, без буфера в RAM на весь объём: одна строка (16,5 КБ PSRAM) + 8 КБ текста.
   HEAVY-слот берётся только вокруг fopen/fread строки и отпускается перед КАЖДОЙ отправкой
   в сеть — фоновые автосейв/бэкап не стоят весь экспорт. Сегмент на время чтения запинен
   (#REC-12). Калибровка — calib_export_present (R7). Обрыв посреди выдачи (сеть, гейт) —
   ESP_FAIL без закрывающего тега и без финального чанка: клиент видит разрыв, а не
   «целый» усечённый файл. Калибровка в файле одна — текущая прибора (как и раньше);
   смена калибровки между сегментами (#FW-62 calib_changed) в n42 не отражается. */
static esp_err_t h_export_n42(httpd_req_t *req)
{
    esp_err_t ret = ESP_FAIL;   /* ESP_OK — только после финального чанка */
    bool ring_only = false;
    char q[32];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        char v[8];
        if (httpd_query_key_value(q, "ring", v, sizeof(v)) == ESP_OK && v[0] == '1') ring_only = true;
    }

    wf_seg_reg_t *reg = NULL;
    wf_exp_step_t *plan = NULL;
    uint16_t *durs = NULL;
    uint8_t *rowbuf = NULL;
    char *hdr = NULL;
    char *acc = NULL;
    spectrum_data_t *sp = NULL;

    reg = heap_caps_malloc(sizeof(wf_seg_reg_t) * WF_SEG_REG_MAX, MALLOC_CAP_SPIRAM);
    if (!reg) goto fail_oom;

    const int plan_cap = 2 * WF_SEG_REG_MAX + 2;
    plan = heap_caps_malloc(sizeof(wf_exp_step_t) * plan_cap, MALLOC_CAP_SPIRAM);
    if (!plan) goto fail_oom;

    durs = heap_caps_calloc(WF_RING_ROWS_DEFAULT, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!durs) goto fail_oom;

    rowbuf = heap_caps_malloc(WF_N42_ROWBUF, MALLOC_CAP_SPIRAM);
    if (!rowbuf) goto fail_oom;

    hdr = heap_caps_malloc(WF_HDR_RESERVE + 1, MALLOC_CAP_SPIRAM);
    if (!hdr) goto fail_oom;

    acc = malloc(WF_N42_ACC);
    if (!acc) goto fail_oom;

    sp = heap_caps_malloc(sizeof(spectrum_data_t), MALLOC_CAP_SPIRAM);
    if (sp) {
        memset(sp, 0, sizeof(*sp));
        spectrum_get_meta(sp);
    }

    wf_status_t s; uint32_t epoch = 0;
    int nreg = spectrogram_export_snapshot(reg, WF_SEG_REG_MAX, durs, WF_RING_ROWS_DEFAULT, &s, &epoch);
    if (nreg < 0) nreg = 0;
    if (ring_only) nreg = 0;

    uint32_t r0 = (s.ring_count <= s.total_rows) ? (s.total_rows - s.ring_count) : 0;
    int nsteps = wf_exp_plan(reg, nreg, r0, s.total_rows, plan, plan_cap);

    if (nsteps <= 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no waterfall data");
        goto cleanup;
    }

    char wf_name[48], wf_disp[80];
    web_build_export_name(wf_name, sizeof(wf_name), "waterfall.n42");
    snprintf(wf_disp, sizeof(wf_disp), "attachment; filename=\"%s\"", wf_name);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", wf_disp);

    bool have_cal = sp ? calib_export_present(sp) : false;

    int n;
    n = snprintf(acc, WF_N42_ACC,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<RadInstrumentData xmlns=\"http://physics.nist.gov/N42/2011/N42\">\n"
        "  <RadInstrumentInformation id=\"inst-1\">\n"
        "    <RadInstrumentManufacturerName>KB Radar</RadInstrumentManufacturerName>\n"
        "    <RadInstrumentModelName>Atom Spectra</RadInstrumentModelName>\n");
    if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;

    if (sp && sp->serial_number[0]) {
        char esc[512];
        web_xml_escape(sp->serial_number, esc, sizeof(esc));
        n = snprintf(acc, WF_N42_ACC, "    <RadInstrumentIdentifier>%s</RadInstrumentIdentifier>\n", esc);
        if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;
    }

    n = snprintf(acc, WF_N42_ACC,
        "    <RadInstrumentClassCode>Spectroscopic Personal Radiation Detector</RadInstrumentClassCode>\n"
        "  </RadInstrumentInformation>\n"
        "  <RadDetectorInformation id=\"det-1\">\n"
        "    <RadDetectorCategoryCode>Gamma</RadDetectorCategoryCode>\n"
        "    <RadDetectorKindCode>CsI</RadDetectorKindCode>\n"
        "  </RadDetectorInformation>\n");
    if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;

    if (have_cal) {
        n = snprintf(acc, WF_N42_ACC, "  <EnergyCalibration id=\"ecal-1\">\n    <CoefficientValues>");
        if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;
        for (int i = 0; i <= sp->calib_order; i++) {
            n = snprintf(acc, WF_N42_ACC, "%s%.9g", i ? " " : "", sp->calibration[i]);
            if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;
        }
        n = snprintf(acc, WF_N42_ACC, "</CoefficientValues>\n  </EnergyCalibration>\n");
        if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;
    }

    n42_exp_t x = { .req = req, .acc = acc, .rowbuf = rowbuf, .hdr = hdr, .have_cal = have_cal, .id = 0, .def_interval = s.interval_sec, .skipped = 0 };

    time_t base = s.started_at + (time_t)r0 * (time_t)s.interval_sec;
    uint32_t ndurs = s.ring_count < WF_RING_ROWS_DEFAULT ? s.ring_count : WF_RING_ROWS_DEFAULT;
    uint32_t rg = r0;
    uint64_t rcum = 0;

    for (int i = 0; i < nsteps; i++) {
        uint32_t skipped_before = x.skipped;
        if (plan[i].kind == WF_EXP_STEP_SEG) {
            if (n42_stream_segment(&x, plan[i].a) == 0) goto cleanup;
        } else if (plan[i].kind == WF_EXP_STEP_RING) {
            if (!n42_stream_ring(&x, plan[i].a, plan[i].b, r0, base, durs, ndurs, epoch, &rg, &rcum)) goto cleanup;
        }
        if (x.skipped == skipped_before) continue;
        // F11: пропуск виден в самом файле; XML-комментарий читатели N42 игнорируют.
        n = snprintf(acc, WF_N42_ACC,
                     "  <!-- AtomSpectra: data skipped: %s %" PRIu32 " (deleted or unreadable) -->\n",
                     plan[i].kind == WF_EXP_STEP_SEG ? "segment" : "rows from", plan[i].a);
        if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;
    }
    n = snprintf(acc, WF_N42_ACC, "</RadInstrumentData>\n");
    if (httpd_resp_send_chunk(req, acc, n) != ESP_OK) goto cleanup;
    if (httpd_resp_send_chunk(req, NULL, 0) != ESP_OK) goto cleanup;
    ret = ESP_OK;

    if (x.skipped) {
        ESP_LOGW(TAG, "n42 export: %" PRIu32 " segment(s)/row(s) vanished before read", x.skipped);
    }
    ESP_LOGI(TAG, "n42 export: %" PRIu32 " measurements, %d plan steps%s", x.id, nsteps, ring_only ? " (ring only)" : "");

cleanup:
    heap_caps_free(reg);
    heap_caps_free(plan);
    heap_caps_free(durs);
    heap_caps_free(rowbuf);
    heap_caps_free(hdr);
    free(acc);
    heap_caps_free(sp);
    return ret;

fail_oom:
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    goto cleanup;
}

/* ---- #REC-11-A1: листинг и отдача сегментов /storage/wf (СТРОГО read-only) ---- */

/* Строгая валидация имени сегмента — anti-traversal для /segment?name=.
   Допускается РОВНО "seg_" + ≥1 десятичная цифра + ".aswf". Любые '/', '\\',
   '.' (кроме расширения), пробелы — отвергаются. Длина 10..24
   ("seg_0.aswf" = 10; запас под многозначный монотонный индекс). */
static bool wf_seg_name_ok(const char *name)
{
    size_t len = name ? strlen(name) : 0;
    if (len < 10 || len > 24) return false;
    if (strncmp(name, "seg_", 4) != 0) return false;
    const char *suf = name + len - 5;              // позиция ".aswf"
    if (strcmp(suf, ".aswf") != 0) return false;
    if (name + 4 == suf) return false;             // должна быть ≥1 цифра
    for (const char *p = name + 4; p < suf; p++)
        if (*p < '0' || *p > '9') return false;    // между seg_ и .aswf — только цифры
    return true;
}

/* #FW-60: wf_seg_read_ids() удалена — чтение шапки при листинге больше не нужно.
   Идентификаторы сегмента (seg_seq, started_at) ведутся в RAM-реестре с момента
   создания файла; единственное чтение шапки с flash осталось в seg_reconcile()
   при старте (spectrogram.c, seg_read_ids_open), где файл и так уже открыт. */

/**
 * Обработчик /segments.
 * Возвращает список сегментов с полями name, idx, bytes, rows, finalized, seg_seq, started_at.
 * seg_seq и started_at читаются из шапки файла и равны null, если файл повреждён или не прочитан.
 * Использует PSRAM для буфера заголовка.
 */
static esp_err_t h_segments(httpd_req_t *req)
{
    /* #FW-60: листинг больше НЕ трогает flash — данные берутся из RAM-реестра, который
       ведётся в точках изменения seg_count. Поэтому HEAVY-гейт здесь не нужен: раньше он
       стоял из-за opendir/stat/fopen по каждому файлу (max 1550 мс при четырёх сегментах),
       теперь обработчик — чистая сериализация из памяти и относится к LIVE-классу.
       Снимок берётся под локом статуса и копируется на стек, дальше лок отпущен: сеть
       не удерживает состояние спектрограммы. */
    /* Снимок берём в PSRAM, а НЕ на стеке: 256 записей × 24 Б = 6 КБ, что превышает
       стек задачи httpd. Первая редакция объявляла массив локально — переполнение
       стека вместо ответа. */
    wf_seg_reg_t *reg = heap_caps_malloc(sizeof(wf_seg_reg_t) * WF_SEG_REG_MAX,
                                         MALLOC_CAP_SPIRAM);
    if (!reg) reg = malloc(sizeof(wf_seg_reg_t) * WF_SEG_REG_MAX);
    if (!reg) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }
    int nreg = spectrogram_seg_registry_snapshot(reg, WF_SEG_REG_MAX);
    /* #FW-61: spectrogram_seg_open_index() отсюда УБРАН — он берёт s_fs_lock без таймаута,
       то есть обработчик мог встать на секунды на ролловере сегмента (fsync ~1 МБ) и
       занять воркер LIVE-полосы. Это ровно то, от чего защищал снятый HEAVY-гейт, и делало
       комментарий «flash не трогаем» неверным. Признак открытого сегмента реестр знает сам:
       finalized==false. */
    httpd_resp_set_type(req, "application/json");

    if (nreg <= 0) {
        free(reg);
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }

    httpd_resp_send_chunk(req, "[", 1);
    for (int i = 0; i < nreg; i++) {
        /* #FW-61: bytes — фактический размер из реестра (stat), а не формула по числу строк.
           Формат строки — wf_seg_list.h (1.2.45: + session, first_seq, t_first, t_last, step). */
        char line[WF_SEG_LIST_LINE];
        int n = wf_seg_list_line(line, sizeof line, &reg[i], i == 0);
        if (n < 0) { free(reg); return ESP_FAIL; }

        if (httpd_resp_send_chunk(req, line, n) != ESP_OK) { free(reg); return ESP_FAIL; }
    }
    free(reg);
    httpd_resp_send_chunk(req, "]", 1);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* GET /api/waterfall/segment?name=seg_NNNNN.aswf -> сырой файл сегмента.
   ИНВАРИАНТ #REC-11-A1: СТРОГО read-only — fopen("rb"), НИКОГДА не удаляем файл
   при отдаче (удаление сегментов — только кольцо keep-last или фаза A2-аплоадер). */
static esp_err_t h_segment(httpd_req_t *req)
{
    /* #PERF-2: у этого эндпоинта есть клиенты, которые на 503 не ретраят в том
       же проходе (scripts/wf_pull_client.py, внешний wf-recorder), поэтому
       короткое ожидание слота предпочтительнее немедленного отказа: сегмент
       при этом не удаляется и заберётся следующим проходом. Ожидание намеренно
       короткое — см. WF_SEGMENT_GATE_WAIT_MS. */
    if (!http_io_gate_enter_wait_or_503(req, WF_SEGMENT_GATE_WAIT_MS)) return ESP_OK;
    char query[96], name[40];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name required");
        return ESP_FAIL;
    }
    if (!wf_seg_name_ok(name)) {
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return ESP_FAIL;
    }
    // #REC-12 (sweep-A): пин ДО fopen, зеркально push-пути (wf_offload/s_seg_pinned) —
    // кольцо make_room и прочие удаления не сотрут файл, пока он уходит в сеть. Снимается
    // на КАЖДОМ выходе ниже: успех, 404, oom, обрыв клиента. Отказ пина = файл прямо
    // сейчас удаляется: 503 + Retry-After — повтор получит либо файл, либо честный 404.
    uint32_t idx = (uint32_t)strtoul(name + 4, NULL, 10);
    if (idx == WF_PIN_NONE) {                 // 4294967295 — такого сегмента быть не может
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_FAIL;
    }
    if (!spectrogram_seg_pin_read(idx)) {
        http_io_gate_leave();
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Retry-After", "1");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"segment-busy\"}");
        return ESP_OK;
    }
    char path[128];
    // %.90s/%.30s: доказуемая граница для -Wformat-truncation (name[40] валидно ≤24).
    snprintf(path, sizeof(path), "%.90s/%.30s", spectrogram_seg_dir(), name);
    FILE *f = fopen(path, "rb");      // read-only: отдаём, не трогая файл
    if (!f) {
        spectrogram_seg_unpin_read(idx);
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_FAIL;
    }

    char *bufp = malloc(4096);
    if (!bufp) {
        fclose(f);
        spectrogram_seg_unpin_read(idx);
        http_io_gate_leave();
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_FAIL;
    }

    char disp[80];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", name);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);

    // F11: длина на момент открытия; меньше или ошибка чтения — ответ обрывается без завершающего
    // чанка (сокет закрывает вызывающий), и клиент видит сбой, а не «готовый» короткий файл.
    struct stat sb;
    size_t rd, sent = 0, want = fstat(fileno(f), &sb) == 0 ? (size_t)sb.st_size : SIZE_MAX;
    bool net_ok = true;
    while (net_ok && (rd = fread(bufp, 1, 4096, f)) > 0) {
        net_ok = httpd_resp_send_chunk(req, bufp, rd) == ESP_OK;   // false — обрыв клиента
        sent += rd;
    }
    bool whole = net_ok && !ferror(f) && sent >= want;
    if (net_ok && !whole) ESP_LOGE(TAG, "%s: read %zu of %zu B, response aborted", name, sent, want);
    free(bufp);
    fclose(f);
    spectrogram_seg_unpin_read(idx);
    if (whole) httpd_resp_send_chunk(req, NULL, 0);
    http_io_gate_leave();
    return whole ? ESP_OK : ESP_FAIL;
}

/* #REC-11 pull: POST /api/waterfall/segment/delete?name=seg_NNNNN.aswf
   PC-клиент подтверждает приём сегмента → удаляем его с Flash. CSRF-protected
   (мутирующий). Имя валидируется wf_seg_name_ok (anti-traversal); удаляется ТОЛЬКО
   завершённый сегмент (не открытый, не pinned). Pull-модель: ПК сам инициирует
   соединение и забирает сегмент через GET /segment, затем этим POST освобождает
   Flash — нулевая входящая поверхность на рабочем ПК (никаких открытых портов). */
static esp_err_t h_segment_delete(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    char query[96], name[40];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name required");
        return ESP_FAIL;
    }
    if (!wf_seg_name_ok(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad name");
        return ESP_FAIL;
    }
    uint32_t idx = (uint32_t)strtoul(name + 4, NULL, 10);
    // #HTTP-FS1: удаляет wf_fs_task; здесь только постановка в очередь — задача httpd
    // не ждёт ни http_io_gate, ни FSLOCK (стоп всех клиентов до 5 с). Открытый/неизвестный
    // сегмент отсекается сразу по RAM-реестру (прежний not-deletable); pinned и прочее
    // wf_fs_task пропускает с WARN — сегмент остаётся в листинге, клиент повторит ack.
    httpd_resp_set_type(req, "application/json");
    int q = spectrogram_seg_delete_async(idx);
    if (q == 0) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"not-deletable\"}");
        return ESP_OK;
    }
    if (q < 0) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "5");
        httpd_resp_sendstr(req, "{\"ok\":false,\"err\":\"busy\"}");
        return ESP_OK;
    }
    httpd_resp_sendstr(req, "{\"ok\":true,\"queued\":true}");
    return ESP_OK;
}

static esp_err_t h_page(httpd_req_t *req)
{
    extern const uint8_t waterfall_html_start[] asm("_binary_waterfall_html_gz_start");
    extern const uint8_t waterfall_html_end[]   asm("_binary_waterfall_html_gz_end");
    httpd_resp_set_type(req, "text/html");
    char tag[24],match[32];
    const uint8_t *sha=esp_app_get_description()->app_elf_sha256;
    snprintf(tag,sizeof tag,"\"wf-%02x%02x%02x%02x%02x%02x%02x%02x\"",sha[0],sha[1],sha[2],sha[3],sha[4],sha[5],sha[6],sha[7]);
    httpd_resp_set_hdr(req,"ETag",tag);
    httpd_resp_set_hdr(req,"Cache-Control","private, no-cache");
    if(httpd_req_get_hdr_value_str(req,"If-None-Match",match,sizeof match)==ESP_OK && !strcmp(tag,match)){
        httpd_resp_set_status(req,"304 Not Modified");
        return httpd_resp_send(req,NULL,0);
    }
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_send(req, (const char *)waterfall_html_start,
                    waterfall_html_end - waterfall_html_start);
    return ESP_OK;
}

static esp_err_t h_ws(httpd_req_t *req)
{
    // N1 (ревью-2): h_ws — ЕДИНСТВЕННЫЙ обработчик и рукопожатия, и КАЖДОГО
    // входящего кадра клиента (второй if ниже) — метим тут, безусловно,
    // чтобы клиентские кадры продолжали считаться активностью, не только
    // сам факт подключения (choke point для этого одного обработчика).
    web_server_note_request_activity(req->uri);
    if (req->method == HTTP_GET) {
        int fd = httpd_req_to_sockfd(req);
        ws_add(fd);
        wf_status_t s;
        spectrogram_get_status(&s);
        char hdr[512];
        int hn = snprintf(hdr, sizeof(hdr),
            "{\"type\":\"header\",\"channels\":%d,\"interval_sec\":%" PRIu32 ",\"total_rows\":%" PRIu32,
            WF_CHANNELS, s.interval_sec, s.total_rows);
        hn = append_calib_json(hdr, hn, sizeof(hdr));
        hn += snprintf(hdr + hn, sizeof(hdr) - hn, "}");
        httpd_ws_frame_t fr = { 0 };
        fr.type    = HTTPD_WS_TYPE_TEXT;
        fr.payload = (uint8_t *)hdr;
        fr.len     = hn;
        httpd_ws_send_frame(req, &fr);
        ESP_LOGI(TAG, "ws client %d connected", fd);
        return ESP_OK;
    }
    httpd_ws_frame_t fr = { 0 };
    esp_err_t r = httpd_ws_recv_frame(req, &fr, 0);
    if (r != ESP_OK) return r;
    if (fr.type == HTTPD_WS_TYPE_CLOSE) {
        ws_del(httpd_req_to_sockfd(req));
    } else if (fr.len) {
        // P3-6: вычитать кадр ЦЕЛИКОМ. httpd_ws_recv_frame с max_len < длины
        // кадра вернёт ESP_ERR_INVALID_SIZE и НЕ извлечёт payload — остаток
        // повредил бы разбор следующего кадра. UI шлёт только мелкие
        // контрол-кадры; аномально большой — повод закрыть соединение.
        if (fr.len > 512) {
            ws_del(httpd_req_to_sockfd(req));
            return ESP_OK;
        }
        uint8_t tmp[512];
        fr.payload = tmp;
        httpd_ws_recv_frame(req, &fr, fr.len);
    }
    return ESP_OK;
}

/* #REC-11-A2: GET /api/waterfall/offload — конфиг + рантайм-статистика выгрузки.
   Пароль НИКОГДА не отдаётся наружу — только флаг has_pass. */
static esp_err_t h_offload_get(httpd_req_t *req)
{
    wf_offload_cfg_t  c; wf_offload_get_cfg(&c);
    wf_offload_stat_t s; wf_offload_get_stat(&s);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject  (root, "enabled",     c.enabled);
    cJSON_AddStringToObject(root, "url",         c.url);
    cJSON_AddStringToObject(root, "user",        c.user);
    cJSON_AddBoolToObject  (root, "has_pass",    c.pass[0] != 0);
    cJSON_AddNumberToObject(root, "sent_ok",     s.sent_ok);
    cJSON_AddNumberToObject(root, "failed",      s.failed);
    cJSON_AddNumberToObject(root, "last_status", s.last_status);
    cJSON_AddNumberToObject(root, "last_ok_at",  (double)s.last_ok_at);
    cJSON_AddBoolToObject  (root, "busy",        s.busy);
    char *out = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    if (!out) httpd_resp_set_status(req, "503 Service Unavailable");   // F-09 (разбор pass3): нет памяти на JSON
    httpd_resp_sendstr(req, out ? out : "{\"ok\":false,\"err\":\"oom\"}");
    if (out) free(out);
    cJSON_Delete(root);
    return ESP_OK;
}

/* #REC-11-A2: POST /api/waterfall/offload — задать конфиг выгрузки.
   Стартуем от текущего конфига: ключ "pass" отсутствует → прежний пароль
   сохраняется (UI не пересылает пароль обратно). */
static esp_err_t h_offload_set(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    char body[512] = { 0 };
    int rl = httpd_req_recv(req, body, sizeof(body) - 1);
    if (rl <= 0) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty"); return ESP_FAIL; }
    body[rl] = 0;
    cJSON *root = cJSON_Parse(body);
    if (!root) { httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json"); return ESP_FAIL; }

    wf_offload_cfg_t c;
    wf_offload_get_cfg(&c);                              // сохранить pass при отсутствии ключа
    cJSON *en   = cJSON_GetObjectItem(root, "enabled");
    if (cJSON_IsBool(en))     c.enabled = cJSON_IsTrue(en);
    cJSON *url  = cJSON_GetObjectItem(root, "url");
    if (cJSON_IsString(url))  snprintf(c.url,  sizeof(c.url),  "%s", url->valuestring);
    cJSON *user = cJSON_GetObjectItem(root, "user");
    if (cJSON_IsString(user)) snprintf(c.user, sizeof(c.user), "%s", user->valuestring);
    cJSON *pass = cJSON_GetObjectItem(root, "pass");
    if (cJSON_IsString(pass)) snprintf(c.pass, sizeof(c.pass), "%s", pass->valuestring);
    cJSON_Delete(root);

    int r = wf_offload_set_cfg(&c);
    httpd_resp_set_type(req, "application/json");
    if (r == WF_OFFLOAD_OK) { httpd_resp_sendstr(req, "{\"ok\":true}"); return ESP_OK; }
    const char *e = (r == WF_OFFLOAD_ERR_BLOCKED) ? "narodmon-blocked"
                  : (r == WF_OFFLOAD_ERR_INVALID) ? "invalid-url"
                  : (r == WF_OFFLOAD_ERR_TASK) ? "task-memory"
                  : (r == WF_OFFLOAD_ERR_NVS)     ? "nvs" : "error";
    char msg[64];
    snprintf(msg, sizeof(msg), "{\"ok\":false,\"err\":\"%s\"}", e);
    httpd_resp_sendstr(req, msg);
    return ESP_OK;
}

// All three handlers execute synchronously on the same HTTP server task.
// Only a fully received and validated file can replace the current curve.
#include <errno.h>
#define CURVE_FILE "/storage/dose_curve.csv"
#define CURVE_TMP  "/storage/dose_curve.tmp"
#define CURVE_BAK  "/storage/dose_curve.bak"

static esp_err_t curve_error(httpd_req_t *req, const char *status, const char *error)
{
    char json[96];
    snprintf(json, sizeof json, "{\"ok\":false,\"error\":\"%s\"}", error);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, status);
    return httpd_resp_sendstr(req, json);
}

static esp_err_t curve_storage_error(httpd_req_t *req)
{
    return curve_error(req, "500 Internal Server Error", "storage");
}

static esp_err_t curve_status(httpd_req_t *req)
{
    int n;
    const char *fmt, *state;
    uint32_t id = spectrogram_dose_curve_status(&n, &fmt, &state);
    bool ready = !strcmp(state, "ready");
    const char *mode = ready ? "curve" : !strcmp(state, "none")
        ? (spectrogram_dose_mode()==1 ? "scalar" : "none") : "unavailable";
    char json[192];
    snprintf(json, sizeof json,
             "{\"ok\":true,\"n\":%d,\"format\":\"%s\",\"state\":\"%s\",\"active\":%s,\"mode\":\"%s\",\"curve_id\":%u}",
             n, fmt, state, ready ? "true" : "false", mode, (unsigned)id);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t h_dose_curve_get(httpd_req_t *req)
{
    char query[96], raw[4];
    if (httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK ||
        httpd_query_key_value(query, "raw", raw, sizeof raw) != ESP_OK ||
        strcmp(raw, "1")) return curve_status(req);

    FILE *f = fopen(CURVE_FILE, "rb");
    if (!f) return errno == ENOENT ? curve_error(req, "404 Not Found", "no_curve")
                                   : curve_storage_error(req);
    httpd_resp_set_type(req, "text/csv; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    char buf[1024];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) { ok = false; break; }
    }
    if (ferror(f)) ok = false;
    if (fclose(f)) ok = false;
    return ok ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}

static esp_err_t h_dose_curve_set(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    size_t left = req->content_len;
    if (!left || left > 64 * 1024) {
        curve_error(req, "400 Bad Request", "invalid_curve");
        return ESP_FAIL; // unread request body
    }
    FILE *f = fopen(CURVE_TMP, "wb");
    if (!f) { curve_storage_error(req); return ESP_FAIL; }
    char buf[512];
    bool ok = true, invalid = false;
    while (left) {
        int rd = httpd_req_recv(req, buf, left < sizeof buf ? left : sizeof buf);
        if (rd <= 0) { fclose(f); unlink(CURVE_TMP); return ESP_FAIL; }
        if (memchr(buf, 0, rd)) invalid = true;
        if (ok && fwrite(buf, 1, rd, f) != (size_t)rd) ok = false;
        left -= (size_t)rd;
    }
    if (fflush(f) || fsync(fileno(f))) ok = false;
    if (fclose(f)) ok = false;
    if (!ok) { unlink(CURVE_TMP); return curve_storage_error(req); }
    int points=0;
    if (invalid || !spectrogram_validate_dose_curve(CURVE_TMP, &points, NULL)) {
        unlink(CURVE_TMP);
        if (points<0) return curve_error(req, "503 Service Unavailable", "no_memory");
        return curve_error(req, "400 Bad Request", "invalid_curve");
    }
    // On boot the loader restores the backup if power failed between renames.
    bool saved = rename(CURVE_FILE, CURVE_BAK) == 0;
    if (!saved && errno != ENOENT) {
        unlink(CURVE_TMP);
        return curve_storage_error(req);
    }
    if (rename(CURVE_TMP, CURVE_FILE)) {
        if (saved && rename(CURVE_BAK, CURVE_FILE)) ESP_LOGE(TAG, "Curve restore failed");
        unlink(CURVE_TMP);
        return curve_storage_error(req);
    }
    if (!spectrogram_load_dose_curve()) {
        if (saved ? rename(CURVE_BAK, CURVE_FILE) : unlink(CURVE_FILE))
            return curve_storage_error(req);
        if (!spectrogram_load_dose_curve()) return curve_storage_error(req);
        return curve_error(req, "503 Service Unavailable", "no_memory");
    }
    if (saved && unlink(CURVE_BAK)) ESP_LOGW(TAG, "Stale backup after curve update");
    return curve_status(req);
}

static esp_err_t h_dose_curve_clear(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    if (unlink(CURVE_BAK) && errno != ENOENT) return curve_storage_error(req);
    if (unlink(CURVE_FILE) && errno != ENOENT) return curve_storage_error(req);
    if (!spectrogram_load_dose_curve()) return curve_storage_error(req);
    return curve_status(req);
}

/* v3: GET /api/waterfall/dose_k */
static esp_err_t h_dose_k_get(httpd_req_t *req)
{
    float k = spectrogram_get_dose_k();
    char resp[48];
    snprintf(resp, sizeof(resp), "{\"dose_k\":%.8g}", (double)k);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* v3: POST /api/waterfall/dose_k  body: {"dose_k": <float>} */
static esp_err_t h_dose_k_set(httpd_req_t *req)
{
    if (!web_csrf_check(req)) return ESP_FAIL;
    char body[64] = {0};
    int recv_len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (recv_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }
    body[recv_len] = '\0';
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON");
        return ESP_FAIL;
    }
    cJSON *it = cJSON_GetObjectItem(root, "dose_k");
    if (it && cJSON_IsNumber(it))
        spectrogram_set_dose_k((float)cJSON_GetNumberValue(it));
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

// F1 (итоговое ревью 25.09): reg() — choke point регистрации REST водопада,
// тот же приём, что трамплин над uris[] в web_server.c (индекс в user_ctx,
// простой массив функций) — отмечает активность ДО вызова настоящего
// обработчика, без правки тел ~19 обработчиков этого файла.
#define WF_REG_MAX 24
// N4 (ревью-2): reg() раньше не проверяла границу — лишний вызов при
// доработке молча писал бы за пределы s_wf_wrap_handlers[]. Число ниже —
// ФАКТИЧЕСКОЕ количество вызовов reg() в web_waterfall_register() (посчитано
// grep'ом на момент фикса); _Static_assert ловит на СБОРКЕ, если кто-то
// поднимет счётчик без пересмотра WF_REG_MAX, runtime-guard в reg() (ниже) —
// если само число регистраций разойдётся сборка/рантайм.
#define WF_REG_COUNT_KNOWN 19
_Static_assert(WF_REG_COUNT_KNOWN <= WF_REG_MAX,
               "WF_REG_MAX меньше известного числа reg()-регистраций");
static esp_err_t (*s_wf_wrap_handlers[WF_REG_MAX])(httpd_req_t *);
static int s_wf_wrap_count;

static esp_err_t wf_activity_trampoline(httpd_req_t *req)
{
    size_t idx = (size_t)(intptr_t)req->user_ctx;
    web_server_note_request_activity(req->uri);
    return s_wf_wrap_handlers[idx](req);
}

static bool s_route_failed;
static void reg(httpd_handle_t srv, const char *uri, httpd_method_t m,
                esp_err_t (*h)(httpd_req_t *))
{
    // N4: рантайм-защёлка — _Static_assert выше проверяет ИЗВЕСТНОЕ число
    // вызовов, но не спасает, если оно разойдётся со счётчиком в рантайме;
    // громкий abort лучше тихой порчи памяти соседних статических данных.
    assert(s_wf_wrap_count < WF_REG_MAX && "WF_REG_MAX overflow (reg())");
    int idx = s_wf_wrap_count++;
    s_wf_wrap_handlers[idx] = h;
    httpd_uri_t u = { .uri = uri, .method = m, .handler = wf_activity_trampoline,
                       .user_ctx = (void *)(intptr_t)idx };
    // issue #52b (sweep-B задача 7): громкий отказ вместо тихого 404.
    esp_err_t rerr = httpd_register_uri_handler(srv, &u);
    if (rerr != ESP_OK) s_route_failed=true;
    if (rerr != ESP_OK)
        ESP_LOGE(TAG, "issue#52b: register '%s' failed: %s", uri, esp_err_to_name(rerr));
}

// LK-08 (1.2.30): долгие выдачи (окно, экспорт, сегмент) идут в отдельной задаче через
// httpd_req_async_handler_begin — поток httpd свободен на время передачи (опросы UI, WS-кадры).
#define WF_DL_MAX         1      // одновременно одна выдача: внутренняя RAM под стек задачи ограничена
#define WF_DL_STACK       6144   // 7168 был на пределе крупнейшего внутреннего блока (7168 Б на гейте 1.2.30); запас смотреть по логу «wf_dl: stack min free»
static volatile int s_dl_active;
static uint32_t s_dl_fallback;
uint32_t wf_dl_fallback_count(void){return __atomic_load_n(&s_dl_fallback,__ATOMIC_RELAXED);}
typedef struct { httpd_req_t *req; esp_err_t (*h)(httpd_req_t *); volatile int *cnt; } wf_dl_job_t;

static void wf_dl_task(void *arg)
{
    wf_dl_job_t j = *(wf_dl_job_t *)arg;
    free(arg);
    esp_err_t rc = j.h(j.req);
    ESP_LOGI(TAG, "wf_dl: stack min free %u B (of %d)", (unsigned)uxTaskGetStackHighWaterMark(NULL), WF_DL_STACK);
    __atomic_fetch_sub(j.cnt, 1, __ATOMIC_SEQ_CST);   // до complete: следующий запрос того же клиента не получит ложный 503
    // ESP_FAIL = обрыв посреди выдачи (контракт синхронных обработчиков): закрыть сессию, клиент увидит разрыв
    if (rc != ESP_OK) httpd_sess_trigger_close(j.req->handle, httpd_req_to_sockfd(j.req));
    httpd_req_async_handler_complete(j.req);
    vTaskDelete(NULL);
}
static esp_err_t wf_dl_busy(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Retry-After", "2");
    // Непрочитанное тело (POST импорта, 32896 Б): ESP_OK заставил бы httpd_req_delete дочитывать его без срока (F1 прохода 3A).
    bool unread = req->content_len > 0;
    if (unread) httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_sendstr(req, "busy");
    return unread ? ESP_FAIL : ESP_OK;
}

static esp_err_t wf_dl_async(httpd_req_t *req, esp_err_t (*h)(httpd_req_t *), volatile int *cnt, int cmax)
{
    if (__atomic_add_fetch(cnt, 1, __ATOMIC_SEQ_CST) > cmax) {
        __atomic_fetch_sub(cnt, 1, __ATOMIC_SEQ_CST);
        return wf_dl_busy(req);
    }
    httpd_req_t *cp = NULL;
    wf_dl_job_t *j = malloc(sizeof(*j));
    if (!j || httpd_req_async_handler_begin(req, &cp) != ESP_OK) {
        free(j);
        __atomic_fetch_sub(cnt, 1, __ATOMIC_SEQ_CST);
        return wf_dl_busy(req);
    }
    j->req = cp; j->h = h; j->cnt = cnt;
    if (xTaskCreatePinnedToCore(wf_dl_task, "wf_dl", WF_DL_STACK, j, h == h_history ? 1 : 5, NULL, 1) != pdPASS) {
        // Живой гейт 1.2.30: крупнейший свободный блок внутренней RAM ~7 КБ — стек может не поместиться. Не отказ, а прежнее
        // поведение: обработчик выполняется здесь же (поток httpd занят, как до 1.2.30), копия запроса закрывается как обычно.
        free(j);
        __atomic_fetch_add(&s_dl_fallback,1,__ATOMIC_RELAXED);
        ESP_LOGW(TAG, "wf_dl: task create failed (int largest %u) -> synchronous fallback",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        esp_err_t rc = h(cp);
        __atomic_fetch_sub(cnt, 1, __ATOMIC_SEQ_CST);
        if (rc != ESP_OK) httpd_sess_trigger_close(cp->handle, httpd_req_to_sockfd(cp));
        httpd_req_async_handler_complete(cp);
    }
    return ESP_OK;
}

// 1.2.31: внешняя обёртка на тот же счётчик (объявлена в web_waterfall.h): импорт фона из web_server.c.
// Синхронный запасной путь wf_dl_async при отказе xTaskCreate для импорта приемлем: 32896 Б по Wi-Fi + запись ≈ одно «Сохранить».
esp_err_t web_async_run(httpd_req_t *req, esp_err_t (*h)(httpd_req_t *))
{
    return wf_dl_async(req, h, &s_dl_active, WF_DL_MAX);
}
static esp_err_t h_window_async(httpd_req_t *req)      { return wf_dl_async(req, h_window, &s_dl_active, WF_DL_MAX); }
static esp_err_t h_history_async(httpd_req_t *req)     { return wf_dl_async(req, h_history, &s_dl_active, WF_DL_MAX); }
static esp_err_t h_export_aswf_async(httpd_req_t *req) { return wf_dl_async(req, h_export_aswf, &s_dl_active, WF_DL_MAX); }
static esp_err_t h_export_n42_async(httpd_req_t *req)  { return wf_dl_async(req, h_export_n42, &s_dl_active, WF_DL_MAX); }
static esp_err_t h_segment_async(httpd_req_t *req)     { return wf_dl_async(req, h_segment, &s_dl_active, WF_DL_MAX); }

// LK-02/03/04 (1.2.30): старт/стоп/очистка/удаление сегмента ждут FSLOCK и окна flash секунды —
// тоже в отдельной задаче, со своим счётчиком (долгая выдача не блокирует Стоп).
#define WF_CTL_MAX        1
static volatile int s_ctl_active;
static esp_err_t h_start_async(httpd_req_t *req)   { return wf_dl_async(req, h_start, &s_ctl_active, WF_CTL_MAX); }
static esp_err_t h_stop_async(httpd_req_t *req)    { return wf_dl_async(req, h_stop, &s_ctl_active, WF_CTL_MAX); }
// Очистка не идёт поверх выдачи окна/экспорта/сегмента (раньше их сериализовал один поток httpd): иначе unlink открытого файла → «delete»
static esp_err_t h_clear_async(httpd_req_t *req)
{
    if (s_dl_active) return wf_dl_busy(req);
    return wf_dl_async(req, h_clear, &s_ctl_active, WF_CTL_MAX);
}
static esp_err_t h_segdel_async(httpd_req_t *req)  { return wf_dl_async(req, h_segment_delete, &s_ctl_active, WF_CTL_MAX); }

bool web_waterfall_register(httpd_handle_t server)
{
    s_server = server;
    if (!s_ws_mutex) s_ws_mutex = xSemaphoreCreateMutex();
    for (int i = 0; i < WF_WS_MAX; i++) { s_ws_fds[i] = 0; s_ws_inflight[i] = 0; }
    s_wf_wrap_count = 0;   // F1: защита от повторного вызова этой функции

    reg(server, "/waterfall",            HTTP_GET,  h_page);
    reg(server, "/api/waterfall/status", HTTP_GET,  h_status);
    reg(server, "/api/waterfall/start",  HTTP_POST, h_start_async);
    reg(server, "/api/waterfall/stop",   HTTP_POST, h_stop_async);
    reg(server, "/api/waterfall/clear",  HTTP_POST, h_clear_async);
    reg(server, "/api/waterfall/config", HTTP_POST, h_config);
    reg(server, "/api/waterfall/window", HTTP_GET,  h_window_async);
    reg(server, "/api/waterfall/history", HTTP_GET, h_history_async);   /* 1.2.44 */
    reg(server, "/api/waterfall/export.aswf", HTTP_GET, h_export_aswf_async);
    reg(server, "/api/waterfall/export.n42",  HTTP_GET, h_export_n42_async);
    // #REC-11-A1: листинг и отдача сегментов (СТРОГО read-only).
    reg(server, "/api/waterfall/segments", HTTP_GET, h_segments);
    reg(server, "/api/waterfall/segment",  HTTP_GET, h_segment_async);
    // #REC-11 pull: удаление сегмента по ack от PC-клиента (CSRF, только завершённый).
    reg(server, "/api/waterfall/segment/delete", HTTP_POST, h_segdel_async);
    // #REC-11-A2: конфиг/статус автономной выгрузки сегментов.
    reg(server, "/api/waterfall/offload",  HTTP_GET,  h_offload_get);
    reg(server, "/api/waterfall/offload",  HTTP_POST, h_offload_set);
    // v3: дозовый коэффициент и кривая
    reg(server, "/api/waterfall/dose_k",            HTTP_GET,  h_dose_k_get);
    reg(server, "/api/waterfall/dose_k",            HTTP_POST, h_dose_k_set);
    reg(server, "/api/waterfall/dose_curve",        HTTP_GET,  h_dose_curve_get);
    reg(server, "/api/waterfall/dose_curve",        HTTP_POST, h_dose_curve_set);
    reg(server, "/api/waterfall/dose_curve/clear",  HTTP_POST, h_dose_curve_clear);

    httpd_uri_t ws = {
        .uri = "/ws/waterfall", .method = HTTP_GET,
        .handler = h_ws, .user_ctx = NULL, .is_websocket = true,
    };
    // issue #52b (sweep-B задача 7): та же громкая проверка, что в reg().
    esp_err_t ws_rerr = httpd_register_uri_handler(server, &ws);
    if (ws_rerr != ESP_OK)
        ESP_LOGE(TAG, "issue#52b: register '/ws/waterfall' failed: %s", esp_err_to_name(ws_rerr));

    spectrogram_set_row_cb(wf_broadcast);
    return !s_route_failed && ws_rerr==ESP_OK;
}
