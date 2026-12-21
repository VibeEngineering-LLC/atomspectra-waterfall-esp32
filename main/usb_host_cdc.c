#include "atomspectra.h"
#include "sd14_trace.h"
#include "shproto.h"
#include "spectrogram.h"
#include "esp_log.h"
#include <inttypes.h>
#include "usb/cdc_acm_host.h"
#include "usb/usb_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"   /* #BRIDGE-1: RX-кольцо декаплинга data_cb */
#include "esp_heap_caps.h"   /* #TCP-5: диагностика свободного DMA-блока перед open */
#include "esp_timer.h"       /* #FW-22: timestamp для last_* полей */
#include "boot_config.h"     /* #59: boot_config_calib_always() */
#include "acq_watch.h"       /* сторож набора после перезагрузки прибора */
#include "sho_watch.h"
#include "shotrace.h"
#include "sho_diag.h"
#include "ota_busy.h"
#include "acq_intent.h"      /* намерение набора по текстовой команде */
#include "calib_autoread.h"  /* #AWF-12: авто-считывание -cal перед -sta */
#include "text_accum.h"      /* #AWF-12b F1: чистая логика накопителя s_text_accum */
#include "cmdlog_glue.h"      /* 1.2.39-t1: журнал команд к прибору */
#include <string.h>

static const char *TAG = "usb_cdc";

// Allocated before USB tasks start. Only one fixed-size event per critical
// section. No CDC callbacks, heap allocation or formatting inside it.
static shotrace_ring_t *s_trace;
static portMUX_TYPE s_trace_mux = portMUX_INITIALIZER_UNLOCKED;
static sho_diag_t s_sho_diag;
static bool s_trace_online;

static void trace_interrupt(bool disconnect)
{
    portENTER_CRITICAL(&s_trace_mux);
    if (disconnect) s_trace_online = false;
    sho_diag_interrupt(&s_sho_diag, (uint64_t)esp_timer_get_time());
    portEXIT_CRITICAL(&s_trace_mux);
}

static void trace_event(shotrace_kind_t kind, uint32_t value)
{
    portENTER_CRITICAL(&s_trace_mux);
    uint64_t now = (uint64_t)esp_timer_get_time();
    if (s_trace) shotrace_push(s_trace, now, kind, value);
    sho_diag_event(&s_sho_diag, kind, value, now);
    if (!s_trace_online && kind == ST_AUTO_BEGIN) sho_diag_interrupt(&s_sho_diag, now);
    portEXIT_CRITICAL(&s_trace_mux);
}

static bool trace_read_one(uint64_t seq, shotrace_event_t *e)
{
    portENTER_CRITICAL(&s_trace_mux);
    bool ok = shotrace_read(s_trace, seq, e);
    portEXIT_CRITICAL(&s_trace_mux);
    return ok;
}

size_t usb_host_cdc_sho_trace(uint64_t since, char *buf, size_t cap)
{
    if (!s_trace) return 0;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        portENTER_CRITICAL(&s_trace_mux);
        uint64_t latest = s_trace->latest;
        uint64_t now = (uint64_t)esp_timer_get_time();
        portEXIT_CRITICAL(&s_trace_mux);
        size_t len = shotrace_format(since, latest, now, trace_read_one, buf, cap);
        if (len) return len;
    }
    return 0;
}

// RX fields are protected by s_rx_diag_mux. All other fields use DIAG_LOCK.
// Readers taking both always take DIAG_LOCK first. Never take a semaphore,
// log or parse payload while holding the RX spinlock.
static portMUX_TYPE s_rx_diag_mux = portMUX_INITIALIZER_UNLOCKED;
static usb_diag_snapshot_t s_diag;
static SemaphoreHandle_t s_diag_mutex = NULL;
#define DIAG_LOCK()   do { if (s_diag_mutex) xSemaphoreTake(s_diag_mutex, portMAX_DELAY); } while (0)
#define DIAG_UNLOCK() do { if (s_diag_mutex) xSemaphoreGive(s_diag_mutex); } while (0)

static inline uint32_t diag_now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// #AWF-12: штамп последнего авто-запроса -cal (гейт calib_autoread_should_request,
// main/calib_autoread.h) — под DIAG_LOCK, тот же мьютекс, что и s_diag.acq_intent.
static uint32_t s_calib_autoread_last_ms;

#define FTDI_SIO_RESET          0
#define FTDI_SIO_SET_MODEM_CTRL 1
#define FTDI_SIO_SET_FLOW_CTRL  2
#define FTDI_SIO_SET_BAUDRATE   3
#define FTDI_SIO_SET_DATA       4
#define FTDI_REQTYPE_OUT        0x40
#define FTDI_FS_PACKET_SIZE     64

static cdc_acm_dev_hdl_t s_cdc_dev = NULL;
static SemaphoreHandle_t s_tx_mutex = NULL;
static sho_watch_t s_sho;                 // DIAG_LOCK
static sho_test_t s_sho_test;             // DIAG_LOCK
static bool s_sho_inflight;
static cdc_acm_dev_hdl_t s_pending_close; // owned only by usb_conn

// #FW-51: silent CDC stall recovery
#define CDC_FAULT_NONE         0
#define CDC_FAULT_DISCONNECT   1
#define CDC_FAULT_ERROR        2
#define CDC_FAULT_RX_WATCHDOG  3
#define CDC_FAULT_BUS_EMPTY    4
#define CDC_FAULT_RECOVER      5  // user/API forced reopen (#FW-43 Retry)
// After open, allow this long before requiring RX (FTDI keep-alive / data).
#define CDC_RX_GRACE_MS        5000u
// Stale RX while handle still open → teardown + reconnect (covers ERROR-without-DISCONNECT).
// ARM must be < WD: after arming at 10 s, require ≥15 s silence (not immediate teardown).
#define CDC_RX_WATCHDOG_MS     15000u
// Don't arm watchdog until open has been up this long (settling + first -inf).
#define CDC_RX_WATCHDOG_ARM_MS 10000u
// Honest is_connected freshness (independent of teardown WD).
#define CDC_RX_STALE_MS         8000u

static void cdc_teardown(uint8_t reason);
// Defer close out of httpd / alien tasks — cdc_acm_host_close from POST /api/usb/recover
// rebooted the board (observed 2026-08-05: Connection reset + uptime reset).
static volatile uint8_t s_teardown_req = 0;
// Defer RX ring/parser reset to usb_rx_worker — xStreamBufferReset from alien tasks
// while Receive is blocked returns pdFAIL and leaves stale bytes / races SHPROTO state.
// usb_conn is the only requester. Worker is the only acknowledger.
static _Atomic uint32_t s_rx_reset_req, s_rx_reset_ack;
static _Atomic uintptr_t s_rx_cookie;
static _Atomic unsigned s_rx_callbacks, s_rx_enabled;
static uintptr_t s_cookie_seq;

static uint8_t s_rx_buf[4096];
static shproto_struct s_rx_packet;

// #BRIDGE-1: RX-кольцо (internal RAM) для декаплинга USB data_cb от разбора.
// Корень бага (репро Аудитора 2026-07-08): handle_rx (cdc data_cb) делал ВЕСЬ разбор
// синхронно — де-FTDI, s_raw_rx_cb (TCP), побайтный feed_shproto → handle_rx_packet →
// spectrum_process_histogram_chunk (8192-сумма + 32КБ memcpy под SPEC_LOCK). Пока
// data_cb висит, CDC-драйвер не переотправляет USB-IN transfer → FTDI FIFO 256Б
// переполняется за 4.3мс @600000 бод → битый CRC свипа + "histogram sweep dropped".
// Проявлялось ТОЛЬКО с TCP-клиентом: tcp_tx (#TCP-1) молотит 256КБ PSRAM-кольцо, и
// контеншен octal-PSRAM-шины замедлял PSRAM-доступы разбора в data_cb (s_hist_staging
// в PSRAM) → data_cb ещё дольше. Фикс: data_cb делает МИНИМУМ (де-FTDI → payload в это
// кольцо, без блокировки), а usb_rx_worker разгребает. Кольцо в INTERNAL RAM (не PSRAM)
// — иммунитет к контеншену PSRAM-шины на самом hot-path.
#define RX_RING_BYTES     (16 * 1024)
#define RX_RING_TRIGGER   1
static StreamBufferHandle_t s_rx_ring = NULL;
static StaticStreamBuffer_t s_rx_ring_struct;
static uint8_t *s_rx_ring_storage = NULL;
static uint32_t s_rx_ring_drops = 0;  // payload-байт потеряно при переполнении кольца

static uint8_t s_tx_buf[256];
static shproto_struct s_tx_packet;

static usb_raw_rx_cb_t s_raw_rx_cb = NULL;
static uint32_t s_rx_cb_count = 0;
static uint32_t rx_timestamp_ms(void)
{
    portENTER_CRITICAL(&s_rx_diag_mux);
    uint32_t ts = s_diag.rx_last_ts_ms;
    portEXIT_CRITICAL(&s_rx_diag_mux);
    return ts;
}

static char s_text_accum[4096];
static int  s_text_accum_len = 0;
// У1 (раунд 3): начала пакетов в s_text_accum и время последнего текстового пакета —
// отложенный дамп (хвост мог оказаться началом нового) разбирается после тишины.
// Все три — только в usb_rx_worker, как и сам аккумулятор.
static text_accum_marks_t s_text_marks;
static uint32_t s_text_last_ms = 0;
static bool     s_text_flush_armed = false;

// #UI-1: кольцо последних текстовых ответов прибора для веб-лога команд (/api/devlog).
// devlog_push() вызывается из cdc-acm data_cb (handle_rx_packet, CMD_TEXT); чтение —
// из httpd-таска (usb_host_cdc_devlog_json). Синхронизация — отдельный мьютекс.
#define DEVLOG_RING   8
#define DEVLOG_TEXTSZ 480
static char     s_devlog_text[DEVLOG_RING][DEVLOG_TEXTSZ];
static uint16_t s_devlog_len [DEVLOG_RING];
static uint32_t s_devlog_seq [DEVLOG_RING];   // seq записи в слоте (0 = пусто)
static uint32_t s_devlog_ms  [DEVLOG_RING];   // #60 (1.2.30): время ПРИЁМА строки, мс с загрузки (esp_timer)
static uint32_t s_devlog_next = 1;            // seq для следующей записи (монотонный)
static SemaphoreHandle_t s_devlog_mutex = NULL;

static void devlog_push(const uint8_t *txt, int len)
{
    if (len <= 0 || !s_devlog_mutex) return;
    if (len > DEVLOG_TEXTSZ - 1) len = DEVLOG_TEXTSZ - 1;
    xSemaphoreTake(s_devlog_mutex, portMAX_DELAY);
    uint32_t seq = s_devlog_next++;
    int slot = seq % DEVLOG_RING;
    memcpy(s_devlog_text[slot], txt, len);
    s_devlog_text[slot][len] = '\0';
    s_devlog_len[slot] = (uint16_t)len;
    s_devlog_seq[slot] = seq;
    s_devlog_ms[slot] = (uint32_t)(esp_timer_get_time() / 1000);
    xSemaphoreGive(s_devlog_mutex);
}

// #FW-2/#FW-3: однократные действия при ПЕРВОМ USB-коннекте после ребута.
// Значения задаёт usb_host_cdc_set_autostart() из main.c (читая boot_config из NVS).
static bool s_boot_autostart_spec = false;
static bool s_boot_autostart_wf   = false;
static _Atomic unsigned s_rst_pending = false;   // Н-4: -rst ждёт ближайшего коннекта
static uint32_t s_rst_pending_gen;            // Н-Д1: поколение сброса, который досылаем
static portMUX_TYPE s_rst_mux = portMUX_INITIALIZER_UNLOCKED; /* C-40: pending и gen — одна пара под spinlock (httpd на ядре 1, usb_conn на ядре 0) */
static void rst_pending_dispatch(void);
static int send_text_command_internal(const char *cmd, const uint32_t *retry_gen);
static bool s_boot_once_done      = false;

// #CMD-1/#AWF-12b: разбор дампа -cal (40 регистров, строки по 8 hex через
// \r\n) — чистая логика в main/text_accum.h (text_accum_is_complete_cal и
// соседи), вынесена туда F1-исправлением (release-gate-1.2.28-code.md).

// Действие по результату text_accum_feed() (main/text_accum.h) — побочные
// эффекты (вызов парсеров spectrum_*, сброс s_text_accum_len, ESP_LOG)
// отдельно от чистой логики роутера, чтобы последнюю тестировать на хосте.
// Н1 раунда 2: ЧТО разбирать — text_accum_result_span(), сбрасывать ли —
// text_accum_result_consumes() (обе чистые, test_text_accum.c). CAL_COEFFS —
// калибровка по CRC-окну без сброса; -inf — с "VERSION " (R1); SHORT_ACK и
// OVERFLOW сбрасывает сама text_accum_feed (RO3).
static void usb_host_cdc_text_sink(void *ctx, text_accum_result_t tar, const char *text)
{
    (void)ctx;
    if (tar == TEXT_ACCUM_TCPOT) spectrum_process_tcpot_response(text);
    else spectrum_process_info_response(text);
}

// У6 (раунд 3): отрезок, '\0' на время разбора, снятие поглощённого и разбор хвоста
// после CAL — в text_accum_dispatch (host-тест поведения, test_text_accum_r3.c).
static void usb_host_cdc_apply_text_accum_result(text_accum_result_t tar)
{
    tar = text_accum_dispatch(tar, s_text_accum, &s_text_accum_len, (int)sizeof(s_text_accum),
                              &s_text_marks, usb_host_cdc_text_sink, NULL);
    if (tar == TEXT_ACCUM_OVERFLOW) ESP_LOGW(TAG, "text accum overflow without trigger, reset");
}

static void handle_rx_packet(void)
{
    // Observe the first validated block / answer before DIAG_LOCK can delay
    // it across a concurrent TX. The trace lock serializes RX and TX events.
    uint32_t off = 0, bins = 0;
    bool hist = s_rx_packet.cmd == CMD_HISTOGRAM &&
                shotrace_hist(s_rx_packet.data, s_rx_packet.len, SPECTRUM_CHANNELS, &off, &bins);
    if (hist && !off) trace_event(ST_HIST_START, bins);
    if (s_rx_packet.cmd == CMD_TEXT)
        trace_event(shotrace_collecting(s_rx_packet.data, s_rx_packet.len) ?
                    ST_COLLECTING : ST_OTHER, s_rx_packet.len);
    // #FW-22: счётчик пакетов по типу
    DIAG_LOCK();
    // #FW-43: любой дошедший сюда пакет уже прошёл CRC → прибор жив и отвечает.
    s_diag.last_shproto_ts_ms = diag_now_ms();
    switch (s_rx_packet.cmd) {
    case CMD_HISTOGRAM:    s_diag.pkt_hist++; s_diag.last_hist_ts_ms = s_diag.last_shproto_ts_ms; break;
    case CMD_TEXT:         s_diag.pkt_text++; break;
    case CMD_STAT:         s_diag.pkt_stat++; break;
    case CMD_OSCILLOSCOPE: s_diag.pkt_osc++; break;
    default:               s_diag.pkt_unknown++; break;
    }
    DIAG_UNLOCK();
    switch (s_rx_packet.cmd) {
    case CMD_HISTOGRAM: {
        uint32_t before = 0;
        bool last = hist && off + bins == SPECTRUM_CHANNELS;
        if (last) {
            trace_event(ST_HIST_LAST, off);
            // This worker is the sole writer of the full-sweep count.
            spectrum_get_hist_stats(&before, NULL);
        }
        spectrum_process_histogram_chunk(s_rx_packet.data, s_rx_packet.len);
        if (last) {
            uint32_t after;
            spectrum_get_hist_stats(&after, NULL);
            if (after != before) trace_event(ST_COMMIT, after);
            else {
                portENTER_CRITICAL(&s_trace_mux);
                sho_diag_expire(&s_sho_diag, (uint64_t)esp_timer_get_time());
                if (s_sho_diag.state == SHO_WATCHING && s_sho_diag.hist)
                    s_sho_diag.state = SHO_MISSED;
                portEXIT_CRITICAL(&s_trace_mux);
            }
        }
        break;
    }
    case CMD_TEXT:
        if (s_rx_packet.len > 0) {
            s_rx_packet.data[s_rx_packet.len] = '\0';
            // #FW-13: LOGD — CDC-таск, консоль UART0 115200 блокирующая: одна строка
            // ~100 симв ≈ 8.7 мс > 4.3 мс FIFO-бюджета FT232R @600000 бод. Текст и так
            // уходит в веб-лог через devlog_push ниже.
            ESP_LOGD(TAG, "Text(%u): %.80s%s", (unsigned)s_rx_packet.len,
                     (const char*)s_rx_packet.data, s_rx_packet.len>80?"...":"");
            devlog_push(s_rx_packet.data, (int)s_rx_packet.len);  // #UI-1: в веб-лог команд
            // #CMD-1/#AWF-12b F1: роутер накопителя — main/text_accum.h
            // (text_accum_feed), чистая логика без побочных эффектов, тестируется
            // на хосте (tests/host/test_text_accum.c). Каждый завершённый ответ
            // сбрасывает аккумулятор, включая короткий "-ok" (F1: без этого дамп
            // -cal, пришедший следом, дописывался после "-ok\r\n" и терялся —
            // release-gate-1.2.28-code.md).
            text_accum_result_t tar = text_accum_feed_m(s_text_accum, &s_text_accum_len,
                (int)sizeof(s_text_accum), &s_text_marks,
                (const char*)s_rx_packet.data, (int)s_rx_packet.len);
            usb_host_cdc_apply_text_accum_result(tar);
            s_text_last_ms = diag_now_ms();
            s_text_flush_armed = (s_text_accum_len > 0);   // У1: что-то осталось — разобрать после тишины
        }
        break;
    case CMD_STAT: {
        uint32_t seconds;
        if (shotrace_stat(s_rx_packet.data, s_rx_packet.len, &seconds)) trace_event(ST_STAT, seconds);
        spectrum_process_stat_packet(s_rx_packet.data, s_rx_packet.len);
        break;
    }
    case CMD_OSCILLOSCOPE:
        break;
    default:
        ESP_LOGW(TAG, "Unknown cmd 0x%02x len=%u", (unsigned)s_rx_packet.cmd, (unsigned)s_rx_packet.len);
        break;
    }
}

static void feed_shproto(const uint8_t *d, size_t n) {
    for (size_t i = 0; i < n; i++) {
        shproto_byte_received(&s_rx_packet, d[i]);
        if (s_rx_packet.ready) { s_rx_packet.ready = false; handle_rx_packet(); }
        // #FW-53: dropped ставится один раз на SHPROTO_FINISH (CRC/короткий кадр) и
        // держится до следующего SHPROTO_START — сбрасывать сразу, иначе инкремент
        // на каждом следующем байте до старта нового пакета.
        else if (s_rx_packet.dropped) {
            s_rx_packet.dropped = false;
            DIAG_LOCK(); s_diag.pkt_bad++; DIAG_UNLOCK();
        }
    }
}

// #BRIDGE-1: consumer RX-кольца. ЕДИНСТВЕННЫЙ, кто зовёт feed_shproto/s_raw_rx_cb.
// Держит весь тяжёлый разбор (shproto → spectrum, включая 32КБ memcpy под SPEC_LOCK)
// и TCP-раздачу ВНЕ CDC data_cb, чтобы приём USB-IN не голодал. Приоритет 6: НИЖЕ
// CDC-драйвера(8) и usb_lib(7) на core0 — не вытесняет USB-сервис; ВЫШЕ httpd(5) —
// успевает разгребать кольцо. Стек 8192: тот же путь разбора (-inf парсер), что
// раньше жил в CDC-таске с 8192 (P1-1 static-буферы уже вынесены).
static bool cdc_rx_ready(void)
{
    return s_rx_reset_ack == s_rx_reset_req;
}

static bool cdc_rx_apply_reset(void)
{
    uint32_t ticket = s_rx_reset_req;
    if (ticket == s_rx_reset_ack) return true;
    if (!s_rx_ring || s_rx_callbacks || xStreamBufferReset(s_rx_ring) != pdPASS)
        return false;
    shproto_init(&s_rx_packet, s_rx_buf, sizeof(s_rx_buf));
    s_text_accum_len = 0;
    s_text_marks = (text_accum_marks_t){0};
    s_text_flush_armed = false;
    spectrum_usb_session_bump();
    s_rx_reset_ack = ticket;
    return cdc_rx_ready();
}

// A callback that entered before revocation holds a reference until finished.
// A callback that entered later must match the new non-reused cookie.
static bool cdc_rx_enter(void *arg)
{
    ++s_rx_callbacks;
    if (arg && (uintptr_t)arg == s_rx_cookie) return true;
    --s_rx_callbacks;
    return false;
}

static void usb_rx_worker(void *arg)
{
    static uint8_t chunk[2048];
    while (1) {
        if (!s_rx_ring) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        // Apply deferred RX path reset only on this task (owns Receive + SHPROTO feed).
        if (!cdc_rx_apply_reset()) { vTaskDelay(1); continue; }
        if (s_text_flush_armed && (diag_now_ms() - s_text_last_ms) >= TEXT_ACCUM_QUIET_MS) {
            s_text_flush_armed = false;
            usb_host_cdc_apply_text_accum_result(text_accum_flush(s_text_accum, &s_text_accum_len,
                (int)sizeof(s_text_accum), &s_text_marks));
        }
        size_t n = xStreamBufferReceive(s_rx_ring, chunk, sizeof(chunk), pdMS_TO_TICKS(200));
        if (!n || !cdc_rx_ready() || !s_rx_enabled || __atomic_load_n(&s_teardown_req, __ATOMIC_ACQUIRE)) continue;                 // таймаут, данных нет
        if (s_raw_rx_cb) s_raw_rx_cb(chunk, n);   // порядок как раньше: raw → parser
        feed_shproto(chunk, n);
    }
}

static bool handle_rx(const uint8_t *data, size_t data_len, void *arg) {
    if (!cdc_rx_enter(arg)) return true;
    if (!s_rx_enabled) { --s_rx_callbacks; return true; }
    // Only the CDC driver task updates these. Publish once per callback.
    static usb_sd14_diag_t rx;
    static uint64_t prev_full_us;
    uint64_t start = esp_timer_get_time();
    uint32_t phase = sd14_flash_phase();
    uint32_t flagged = 0, dropped = 0;
    uint32_t cb_count = __atomic_add_fetch(&s_rx_cb_count, 1u, __ATOMIC_RELAXED);
    uint32_t gap = usb_sd14_gap(&rx, cb_count == 1 ? 0 : prev_full_us, start, data_len);
    prev_full_us = data_len == USB_SD14_IN_BYTES ? start : 0;
    // #BRIDGE-1: data_cb — МИНИМУМ. Де-FTDI (снять 2 status-байта с каждого 64-байтного
    // USB-пакета — привязка к границам USB-кадра видна только здесь), проверить
    // line-status, сложить payload в RX-кольцо без блокировки. Разбор — в usb_rx_worker.
    for (size_t off=0; off<data_len; ) {
        size_t ch=data_len-off; if(ch>64)ch=64; if(ch<2)break;
        if (usb_sd14_status(&rx, data[off+1], ch==2, start, phase, gap))
            flagged++;
        if (ch==2) break;
        if (s_rx_ring) {
            size_t put = xStreamBufferSend(s_rx_ring, data+off+2, ch-2, 0);  // 0 = не блокировать
            if (put < ch-2) dropped += (uint32_t)((ch-2) - put);      // кольцо переполнено
        } else {
            // фоллбэк: кольцо не выделилось — старый синхронный путь прямо в data_cb
            if(s_raw_rx_cb) s_raw_rx_cb(data+off+2,ch-2);
            feed_shproto(data+off+2,ch-2);
        }
        off+=ch;
    }
    // The single CDC task publishes every completed callback, including
    // status-only transfers. A reader can never observe a torn RX snapshot.
    uint32_t now_ms = (uint32_t)(start / 1000);
    portENTER_CRITICAL(&s_rx_diag_mux);
    s_diag.rx_cb_count = cb_count;
    s_diag.rx_bytes += (uint32_t)data_len;
    s_diag.rx_last_ts_ms = now_ms;
    s_diag.rx_last_len = (uint32_t)data_len;
    // Raw until copied by usb_host_cdc_diag_snapshot().
    if (data_len) memcpy(s_diag.rx_last_first16_hex, data, data_len < 16 ? data_len : 16);
    s_diag.drv_task_alive_ts_ms = s_diag.rx_last_ts_ms;
    s_diag.line_status_errors += flagged;
    s_rx_ring_drops += dropped;
    rx.rx_cb_last_us = (uint32_t)(esp_timer_get_time() - start);
    if (rx.rx_cb_last_us > rx.rx_cb_max_us) rx.rx_cb_max_us = rx.rx_cb_last_us;
    s_diag.rx14 = rx;
    portEXIT_CRITICAL(&s_rx_diag_mux);
    --s_rx_callbacks;
    return true;
}

// #FW-51/#FW-43: after unplug/replug the RX SHPROTO state machine can sit mid-frame
// (partial bytes from the old session). FTDI keep-alive still refreshes rx_last_ts →
// spectrometer_dead() stays true forever and -inf answers never parse. Reset parser
// + drain the RX ring on every teardown and before each successful open.
static void cdc_reset_rx_path(void)
{
    // Signal usb_rx_worker; do not reset the stream buffer from teardown/open
    // (alien task vs blocked Receive → pdFAIL / stale mid-frame).
    s_rx_enabled = 0;
    s_rx_cookie = 0;
    ++s_rx_reset_req;
}

static bool cdc_wait_rx_path_reset(void)
{
    for (int i = 0; i < 50 && !cdc_rx_ready(); ++i) vTaskDelay(pdMS_TO_TICKS(10) + 1);
    return cdc_rx_ready();
}

// #FW-51: unified close path for DISCONNECT / CDC ERROR / RX watchdog / empty bus.
// Clears s_cdc_dev first so is_connected() and concurrent event callbacks see offline
// immediately (no false-green). Safe if already torn down (claim under DIAG_LOCK).
static void cdc_teardown(uint8_t reason)
{
    cdc_acm_dev_hdl_t h;
    // Only usb_conn tears down. Events request it without waiting for an OUT.
    if (!s_tx_mutex || xSemaphoreTake(s_tx_mutex,pdMS_TO_TICKS(1500))!=pdTRUE) {
        __atomic_store_n(&s_teardown_req,reason,__ATOMIC_RELEASE);
        return;
    }
    DIAG_LOCK();
    cdc_reset_rx_path();
    h = s_cdc_dev;
    s_cdc_dev = NULL;
    s_diag.cdc_open = false;
    trace_interrupt(true);
    sho_test_end(&s_sho_test, diag_now_ms());
    s_sho_test.streak = 0;
    s_sho_test.latest = 0;
    s_sho.active = false;
    s_diag.sho_last_commit_ms = 0;
    if (h) {
        if (reason == CDC_FAULT_ERROR) s_diag.cdc_error_count++;
        if (reason == CDC_FAULT_RX_WATCHDOG) s_diag.rx_watchdog_trips++;
        if (reason == CDC_FAULT_BUS_EMPTY) s_diag.bus_empty_trips++;
        if (reason != CDC_FAULT_NONE) {
            s_diag.last_fault_reason = reason;
            s_diag.last_fault_ts_ms = diag_now_ms();
        }
    }
    DIAG_UNLOCK();
    if (h)
        spectrum_t1_on_cdc_teardown();

    if (h) {
        esp_err_t cerr = cdc_acm_host_close(h);
        if (cerr != ESP_OK) {
            s_pending_close=h;
            ESP_LOGW(TAG, "cdc_acm_host_close: %s (reason=%u)", esp_err_to_name(cerr), (unsigned)reason);
        }
    }

    xSemaphoreGive(s_tx_mutex);

    static const char *const names[] = {
        "none", "disconnect", "error", "rx_watchdog", "bus_empty", "recover"
    };
    const char *n = (reason < sizeof(names)/sizeof(names[0])) ? names[reason] : "?";
    ESP_LOGW(TAG, "CDC teardown reason=%s (%u) — reconnect armed", n, (unsigned)reason);
}

static void handle_event(const cdc_acm_host_dev_event_data_t *event, void *user_ctx)
{
    if (!cdc_rx_enter(user_ctx)) return;
    switch (event->type) {
    case CDC_ACM_HOST_ERROR:
        // #FW-51: previously log-only → silent stall with false-green connected.
        ESP_LOGE(TAG, "CDC error — tearing down for reconnect");
        __atomic_store_n(&s_teardown_req, CDC_FAULT_ERROR, __ATOMIC_RELEASE);
        break;
    case CDC_ACM_HOST_DEVICE_DISCONNECTED:
        ESP_LOGW(TAG, "Device disconnected");
        __atomic_store_n(&s_teardown_req, CDC_FAULT_DISCONNECT, __ATOMIC_RELEASE);
        break;
    default:
        break;
    }
    --s_rx_callbacks;
}

static bool enum_filter_cb(const usb_device_desc_t *dev_desc, uint8_t *bConfigurationValue)
{
    ESP_LOGI(TAG, "USB device enumerated: VID=%04x PID=%04x class=%d subclass=%d",
             dev_desc->idVendor, dev_desc->idProduct,
             dev_desc->bDeviceClass, dev_desc->bDeviceSubClass);
    // #FW-22: снапшот последнего увиденного устройства (даже если VID/PID не наш)
    DIAG_LOCK();
    s_diag.enum_cb_count++;
    s_diag.last_seen_vid = dev_desc->idVendor;
    s_diag.last_seen_pid = dev_desc->idProduct;
    s_diag.last_seen_class = dev_desc->bDeviceClass;
    s_diag.last_seen_subclass = dev_desc->bDeviceSubClass;
    s_diag.last_seen_ts_ms = diag_now_ms();
    DIAG_UNLOCK();
    *bConfigurationValue = 1;
    return true;
}

static void usb_host_lib_task(void *arg)
{
    while (1) {
        uint32_t event_flags;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        DIAG_LOCK();
        s_diag.last_host_event_flags = event_flags;
        s_diag.host_event_ts_ms = diag_now_ms();
        DIAG_UNLOCK();
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

#include "in21.h"
static void try_open_device(void)
{
    if (s_cdc_dev || !s_tx_mutex) return;
    if(s_pending_close) {
        if(cdc_acm_host_close(s_pending_close)!=ESP_OK) return;
        s_pending_close=NULL;
    }

    if (s_cookie_seq == UINTPTR_MAX) return;
    if (!s_rx_reset_req || s_rx_cookie) cdc_reset_rx_path();
    if (!cdc_wait_rx_path_reset() || __atomic_load_n(&s_teardown_req, __ATOMIC_ACQUIRE)) return;
    uintptr_t cookie = ++s_cookie_seq;
    const cdc_acm_host_device_config_t dev_config = {
        .connection_timeout_ms = 5000,
        .out_buffer_size = 1024,
        .in_buffer_size = USB_SD14_IN_BYTES,        /* #TCP-5: откат до 1024 — 36КБ → ESP_ERR_NO_MEM (DMA largest_block=31744). Тест на native Linux отложен до починки железа */
        .event_cb = handle_event,
        .data_cb = handle_rx,
        .user_arg = (void *)cookie,
    };

    static int s_attempt = 0;
    s_attempt++;

    int num_devs = 0;
    uint8_t dev_addrs[8];
    usb_host_device_addr_list_fill(sizeof(dev_addrs)/sizeof(dev_addrs[0]), dev_addrs, &num_devs);
    DIAG_LOCK(); s_diag.bus_devs_now = (uint8_t)num_devs; s_diag.conn_task_alive_ts_ms = diag_now_ms(); DIAG_UNLOCK();
    if (num_devs > 0 && (s_attempt <= 3 || (s_attempt % 15) == 0)) {
        ESP_LOGI(TAG, "USB bus: %d device(s) enumerated (addrs:", num_devs);
        for (int i = 0; i < num_devs; i++) ESP_LOGI(TAG, "  addr=%d", dev_addrs[i]);
    }

    /* #TCP-5 диагностика: сколько DMA/internal RAM реально доступно перед аллокацией in_buffer (36КБ) */
    if (s_attempt <= 3 || (s_attempt % 15) == 0) {
        ESP_LOGW(TAG, "#TCP-5 DMA free: largest_block=%u total=%u | INTERNAL largest=%u total=%u | want in_buf=%u",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)dev_config.in_buffer_size);
    }

    // #FW-22: dma-снимок перед open (для web-diag)
    DIAG_LOCK();
    s_diag.dma_free_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    s_diag.dma_free_total   = heap_caps_get_free_size(MALLOC_CAP_DMA);
    s_diag.open_attempts    = (uint32_t)s_attempt;
    DIAG_UNLOCK();

    // The driver may deliver the first callback during open.
    in21_ready(0);
    __atomic_store_n(&s_rx_cb_count, 0u, __ATOMIC_RELAXED);
    s_rx_cookie = cookie;
    esp_err_t err = cdc_acm_host_open_vendor_specific(ANALYZER_VID, ANALYZER_PID, 0, &dev_config, &s_cdc_dev);
    DIAG_LOCK();
    s_diag.last_open_errno = (int32_t)err;
    s_diag.last_open_ts_ms = diag_now_ms();
    s_diag.cdc_open = (err == ESP_OK);
    portENTER_CRITICAL(&s_trace_mux);
    s_trace_online = s_diag.cdc_open && s_cdc_dev != NULL;
    portEXIT_CRITICAL(&s_trace_mux);
    DIAG_UNLOCK();
    if (err != ESP_OK) {
        cdc_reset_rx_path();
        if (s_attempt <= 3 || (s_attempt % 15) == 0) {
            ESP_LOGW(TAG, "open failed: %s (attempt %d, devs_on_bus=%d)", esp_err_to_name(err), s_attempt, num_devs);
        }
        return;
    }
    spectrum_t1_on_cdc_open(diag_now_ms());

    // #FW-51: count successful reconnects (attempt>1 means we opened before or retried).
    if (s_attempt > 1) {
        DIAG_LOCK(); s_diag.reconnect_ok++; DIAG_UNLOCK();
    }

    // #FW-22: захват результата каждого FTDI control-request в bitmask
    uint8_t ftdi_mask = 0;
    esp_err_t fe = ESP_OK, flast = ESP_OK;
    fe = cdc_acm_host_send_custom_request(s_cdc_dev,FTDI_REQTYPE_OUT,FTDI_SIO_RESET,0,0,0,NULL);        if (fe==ESP_OK) ftdi_mask |= 0x01; else flast = fe;
    fe = cdc_acm_host_send_custom_request(s_cdc_dev,FTDI_REQTYPE_OUT,FTDI_SIO_SET_BAUDRATE,5,0,0,NULL); if (fe==ESP_OK) ftdi_mask |= 0x02; else flast = fe;
    fe = cdc_acm_host_send_custom_request(s_cdc_dev,FTDI_REQTYPE_OUT,FTDI_SIO_SET_DATA,0x0008,0,0,NULL);if (fe==ESP_OK) ftdi_mask |= 0x04; else flast = fe;
    fe = cdc_acm_host_send_custom_request(s_cdc_dev,FTDI_REQTYPE_OUT,FTDI_SIO_SET_FLOW_CTRL,0,0,0,NULL);if (fe==ESP_OK) ftdi_mask |= 0x08; else flast = fe;
    fe = cdc_acm_host_send_custom_request(s_cdc_dev,FTDI_REQTYPE_OUT,FTDI_SIO_SET_MODEM_CTRL,0x0303,0,0,NULL); if (fe==ESP_OK) ftdi_mask |= 0x10; else flast = fe;
    fe = cdc_acm_host_send_custom_request(s_cdc_dev,FTDI_REQTYPE_OUT,FTDI_SIO_RESET,1,0,0,NULL);        if (fe==ESP_OK) ftdi_mask |= 0x20; else flast = fe;
    fe = cdc_acm_host_send_custom_request(s_cdc_dev,FTDI_REQTYPE_OUT,FTDI_SIO_RESET,2,0,0,NULL);        if (fe==ESP_OK) ftdi_mask |= 0x40; else flast = fe;
    in21_ready(ftdi_mask==0x7f);
    uint32_t initial_commits;
    spectrum_get_sweep_stats(&initial_commits, NULL);
    DIAG_LOCK();
    s_diag.ftdi_step_ok_mask = ftdi_mask;
    s_diag.ftdi_last_errno = (int32_t)flast;
    s_sho.commits = initial_commits;
    s_sho_test.real = initial_commits;
    s_sho.active = false;
    DIAG_UNLOCK();
    ESP_LOGI(TAG, "FTDI configured baud=%u 8N1", ANALYZER_BAUD);
    ESP_LOGI(TAG, "Analyzer connected (VID=%04x PID=%04x)", ANALYZER_VID, ANALYZER_PID);
    if (ftdi_mask != 0x7f || __atomic_load_n(&s_teardown_req, __ATOMIC_ACQUIRE)) {
        cdc_teardown(CDC_FAULT_ERROR);
        return;
    }
    s_rx_enabled = 1;
    // Give FTDI + MCU UART more settle time after USB re-enum (100 ms was tight on replug).
    vTaskDelay(pdMS_TO_TICKS(300));

    if (__atomic_load_n(&s_teardown_req,__ATOMIC_ACQUIRE)) return;
    // -inf on open; on reconnect retry a few times — otherwise dead banner sticks while
    // FTDI keep-alive alone keeps is_connected/spectrometer_dead armed.
    bool will_be_first = !s_boot_once_done;
    int tries = will_be_first ? 1 : 4;
    for (int t = 0; t < tries; t++) {
        if (t > 0) {
            vTaskDelay(pdMS_TO_TICKS(400 * t));  // 400, 800, 1200 ms
            ESP_LOGW(TAG, "retry -inf after reconnect (%d/%d)", t + 1, tries);
        }
        // Take mutex BEFORE touching s_tx_packet/s_tx_buf — a parallel sender holding
        // the mutex must not see shproto_init mid-flight.
        if (s_tx_mutex && xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGW(TAG, "-inf skipped: tx mutex busy");
            break;
        }
        shproto_init(&s_tx_packet, s_tx_buf, sizeof(s_tx_buf));
        shproto_packet_start(&s_tx_packet, CMD_TEXT);
        const char *cmd = "-inf";
        while (*cmd) shproto_packet_add_data(&s_tx_packet, *cmd++);
        shproto_packet_add_data(&s_tx_packet, '\0');
        shproto_packet_complete(&s_tx_packet);
        trace_interrupt(false);
        esp_err_t txerr = cdc_acm_host_data_tx_blocking(s_cdc_dev, s_tx_packet.data, s_tx_packet.len, 1000);
        DIAG_LOCK();
        s_diag.tx_packets++; s_diag.tx_bytes += s_tx_packet.len;
        s_diag.last_tx_ts_ms = diag_now_ms(); s_diag.last_tx_errno = (int32_t)txerr;
        strncpy(s_diag.last_tx_cmd, "-inf", sizeof(s_diag.last_tx_cmd)-1); s_diag.last_tx_cmd[sizeof(s_diag.last_tx_cmd)-1]='\0';
        DIAG_UNLOCK();
        ESP_LOGI(TAG, "Sent -inf (%u bytes) rc=%s try=%d", (unsigned)s_tx_packet.len, esp_err_to_name(txerr), t + 1);
        if (will_be_first) {
            if (s_tx_mutex) xSemaphoreGive(s_tx_mutex);
            break;
        }
        // Wait briefly for a CRC-valid SHPROTO (text/-inf answer or hist/stat).
        // Mutex stays held so /api/command cannot TX during this window.
        vTaskDelay(pdMS_TO_TICKS(500));
        DIAG_LOCK();
        uint32_t sh_ts = s_diag.last_shproto_ts_ms;
        uint32_t open_ts = s_diag.last_open_ts_ms;
        DIAG_UNLOCK();
        bool alive = (sh_ts >= open_ts);
        if (s_tx_mutex) xSemaphoreGive(s_tx_mutex);
        if (alive) {
            ESP_LOGI(TAG, "SHPROTO after -inf (sh=%u open=%u) — reconnect alive", (unsigned)sh_ts, (unsigned)open_ts);
            break;
        }
    }

    // Однократно отметить, что первый коннект после ребута состоялся: автозапуск
    // (#FW-2) и очистка прибора (#FW-3) применяются ровно один раз за boot, не на
    // каждый реконнект.
    bool first_connect = !s_boot_once_done;
    s_boot_once_done = true;

    // #FW-3 (очистка при старте), Сброс без прибора и Сброс до перезагрузки без
    // сохранения (reset.mark) — -rst прибору на КАЖДОМ коннекте, пока не уйдёт
    // (Н-4/Н-3.3/Н-1.4 release-gate 1.2.29; до записи/автозапуска, как раньше).
    // Н-Д1: досылать, только пока ТОТ ЖЕ сброс не выполнен — иначе поздний реконнект
    // (через часы) стёр бы набор, принятый по таймауту или начатый новым Сбросом.
    if (s_rst_pending) {
        vTaskDelay(pdMS_TO_TICKS(100));
        rst_pending_dispatch();
    }

    if (spectrogram_is_recording()) {
        // #REC-6: если на момент (ре)коннекта водопад пишется — возобновить набор
        // спектра на приборе (-sta). Защищает от случайной остановки анализатора и
        // от ситуации «ESP ребутнулся, восстановил запись, но прибор уже не набирает».
        // Запись уже идёт → автозапуск #FW-2 не нужен (намеренно пропускаем).
        // -rst очистки при старте #FW-3 (У-2) ушёл выше, общим путём s_rst_pending.
        vTaskDelay(pdMS_TO_TICKS(100));
        usb_host_send_text_command("-sta");
        ESP_LOGW(TAG, "recording active — resent -sta to resume acquisition");
    } else if (first_connect) {
        // #FW-3: -rst очистки при старте ушёл выше (s_rst_pending): локальный
        // spectrum_reset() сделан в main.c на boot, -rst синхронизирует прибор.
        // #FW-2: автозапуск при старте платы (по настройкам NVS, по умолчанию OFF).
        if (s_boot_autostart_wf) {
            vTaskDelay(pdMS_TO_TICKS(100));
            spectrogram_start();              // начать запись водопада (сегменты)
            usb_host_send_text_command("-sta");
            ESP_LOGW(TAG, "FW-2: boot autostart — waterfall recording started");
        } else if (s_boot_autostart_spec) {
            vTaskDelay(pdMS_TO_TICKS(100));
            usb_host_send_text_command("-sta");
            ESP_LOGW(TAG, "FW-2: boot autostart — spectrum acquisition started");
        }
    }
}

void usb_host_cdc_set_autostart(bool autostart_spectrum, bool autostart_waterfall, bool clear_spectrum)
{
    s_boot_autostart_spec = autostart_spectrum;
    s_boot_autostart_wf   = autostart_waterfall;
    (void)clear_spectrum;   // F-14: очистка при старте идёт через main.c (#FW-3), флаг здесь не нужен
}

// C-40/F-06: досылка отложенного -rst — на коннекте и в тике usb_conn (живое соединение).
// Запрос забирается атомарно; при неудаче возвращается, только если не пришёл новый.
static void rst_pending_dispatch(void)
{
    bool p;
    uint32_t g;
    portENTER_CRITICAL(&s_rst_mux);
    p = s_rst_pending;
    g = s_rst_pending_gen;
    s_rst_pending = false;
    portEXIT_CRITICAL(&s_rst_mux);

    if (!p) return;

    if (!spectrum_reset_still_undelivered(g)) {
        ESP_LOGI(TAG, "pending -rst dropped: reset already delivered or superseded");
        return;
    }

    int rc = send_text_command_internal("-rst", &g);
    if (rc == RESET_SUPERSEDED || rc == RESET_UNCERTAIN || rc == RESET_FINALIZE_ERROR) {
        if (rc == RESET_FINALIZE_ERROR) ESP_LOGE(TAG, "Reset sent; unable to persist delivery");
        return;
    }
    if (rc == 0) {
        ESP_LOGW(TAG, "pending -rst sent to device (FW-3 boot clear / Reset not delivered)");
        return;
    }

    portENTER_CRITICAL(&s_rst_mux);
    if (!s_rst_pending) {
        s_rst_pending = true;
        s_rst_pending_gen = g; /* более новый запрос не затирать */
    }
    portEXIT_CRITICAL(&s_rst_mux);

    ESP_LOGW(TAG, "pending -rst: send failed, retry in 2 s");
}

void usb_host_cdc_request_rst(void)
{
    uint32_t g = spectrum_reset_gen();
    portENTER_CRITICAL(&s_rst_mux);
    s_rst_pending_gen = g;
    s_rst_pending = true;
    portEXIT_CRITICAL(&s_rst_mux);
}

// Caller owns DIAG_LOCK. Never take the OTA or spectrum locks inside it.
static bool sho_ready_locked(void)
{
    return s_cdc_dev && s_diag.cdc_open && s_diag.ftdi_step_ok_mask == 0x7f &&
           !s_rst_pending && !__atomic_load_n(&s_teardown_req, __ATOMIC_ACQUIRE);
}

bool usb_host_cdc_sho_test_start(uint32_t *started_ms, uint32_t *duration_ms)
{
    if (!s_tx_mutex || !started_ms || !duration_ms || ota_busy_is_busy() ||
        !usb_host_cdc_is_connected() || tcp_bridge_client_connected()) return false;
    uint32_t commits;
    spectrum_get_sweep_stats(&commits, NULL);
    uint32_t gen = spectrum_reset_gen();
    if (spectrum_reset_still_undelivered(gen) || xSemaphoreTake(s_tx_mutex, 0) != pdTRUE)
        return false;
    DIAG_LOCK();
    uint32_t now = diag_now_ms();
    bool ok = sho_test_start(&s_sho_test, &s_sho, now, gen, commits, s_diag.acq_intent,
                             sho_ready_locked() && !s_sho_inflight &&
                             now - s_diag.last_tx_ts_ms >= SHO_QUIET_MS);
    DIAG_UNLOCK();
    xSemaphoreGive(s_tx_mutex);
    if (ok) { *started_ms = now; *duration_ms = SHO_TEST_MS; }
    return ok;
}

static void sho_tick(void)
{
    if (!s_cdc_dev || !s_tx_mutex) return;
    uint32_t commits;
    spectrum_get_sweep_stats(&commits, NULL);
    uint32_t gen = spectrum_reset_gen();
    bool ready = usb_host_cdc_is_connected() && !tcp_bridge_client_connected() &&
                 !ota_busy_is_busy() && !spectrum_reset_still_undelivered(gen);
    // Nonblocking: normal commands (including -inf and -rst) always go first.
    if (xSemaphoreTake(s_tx_mutex, 0) != pdTRUE) return;
    DIAG_LOCK();
    uint32_t now = diag_now_ms();
    cdc_acm_dev_hdl_t h = s_cdc_dev;
    ready = ready && sho_ready_locked();
    uint32_t visible = h ? sho_test_observe(&s_sho_test, &s_sho, now, commits, gen,
                                            s_diag.acq_intent, ready) : commits;
    uint32_t observed_ms = 0;
    bool due = h && sho_poll(&s_sho, now, visible, gen, s_diag.acq_intent,
                             ready, s_diag.last_tx_ts_ms, &observed_ms);
    s_diag.sho_last_commit_ms = s_sho_test.latest;
    bool test_tx = due && s_sho_test.active;
    if (due) {
        s_sho_inflight = true;
        sho_requested(&s_sho, now);
        s_diag.sho_last_ts_ms = now;
        s_diag.sho_last_gap_ms = now - s_sho.since;
    }
    DIAG_UNLOCK();
    if (!due) {
        xSemaphoreGive(s_tx_mutex);
        return;
    }
    static const char cmd[] = "-sho";
    shproto_init(&s_tx_packet, s_tx_buf, sizeof(s_tx_buf));
    shproto_packet_start(&s_tx_packet, CMD_TEXT);
    for (size_t i = 0; i < sizeof(cmd); ++i) shproto_packet_add_data(&s_tx_packet, cmd[i]);
    shproto_packet_complete(&s_tx_packet);
    uint32_t seq = cmdlog_glue_record(cmdlog_glue_src_from_task(), cmd, sizeof(cmd)-1, 1);
    trace_event(ST_AUTO_BEGIN, 0);
    esp_err_t err = cdc_acm_host_data_tx_blocking(h, s_tx_packet.data, s_tx_packet.len, 1000);
    trace_event(ST_AUTO_END, (uint32_t)err);
    DIAG_LOCK();
    s_diag.tx_packets++;
    s_diag.tx_bytes += s_tx_packet.len;
    s_diag.last_tx_ts_ms = diag_now_ms();
    s_diag.last_tx_errno = (int32_t)err;
    memcpy(s_diag.last_tx_cmd, cmd, sizeof(cmd));
    if (test_tx && err == ESP_OK) s_sho_test.sent = now;
    if (err == ESP_OK) s_diag.sho_auto_count++;
    else s_diag.sho_auto_errors++;
    s_sho_inflight = false;
    DIAG_UNLOCK();
    xSemaphoreGive(s_tx_mutex);
    cmdlog_glue_result(seq, err == ESP_OK, err == ESP_OK ? 0 : -1);
}

static void usb_connect_task(void *arg)
{
    (void)arg;
    while (1) {
        // Deferred teardown (recover / optionally future callers) — must run here,
        // not on the httpd task that services POST /api/usb/recover.
        {
            uint8_t reason = __atomic_exchange_n(&s_teardown_req, 0, __ATOMIC_ACQ_REL);
            if (reason) cdc_teardown(reason);
        }

        // #FW-51: health checks while handle claims open — recover without waiting
        // for a DISCONNECTED event that never arrives after CDC_ACM_HOST_ERROR.
        if (s_cdc_dev) {
            int num_devs = 0;
            uint8_t dev_addrs[8];
            usb_host_device_addr_list_fill(sizeof(dev_addrs)/sizeof(dev_addrs[0]),
                                          dev_addrs, &num_devs);
            DIAG_LOCK();
            s_diag.bus_devs_now = (uint8_t)num_devs;
            s_diag.conn_task_alive_ts_ms = diag_now_ms();
            uint32_t open_ts = s_diag.last_open_ts_ms;
            uint32_t rx_ts = rx_timestamp_ms();
            uint32_t now = diag_now_ms();
            DIAG_UNLOCK();

            uint32_t open_age = now - open_ts;
            if (open_age >= CDC_RX_WATCHDOG_ARM_MS) {
                if (num_devs == 0) {
                    ESP_LOGW(TAG, "bus empty while CDC open (age=%u ms) — teardown",
                             (unsigned)open_age);
                    cdc_teardown(CDC_FAULT_BUS_EMPTY);
                } else {
                    uint32_t rx_age = (rx_ts >= open_ts) ? (now - rx_ts) : open_age;
                    if (rx_age >= CDC_RX_WATCHDOG_MS) {
                        ESP_LOGW(TAG, "RX watchdog: rx_age=%u ms open_age=%u ms — teardown",
                                 (unsigned)rx_age, (unsigned)open_age);
                        cdc_teardown(CDC_FAULT_RX_WATCHDOG);
                    }
                }
            }
        }

        // Сторож набора (acq_watch.h): намерение RUN, а гистограмм нет ACQ_WATCH_MS — прибор
        // перезагрузился и встал. RX-сторож выше этого не видит: статус FTDI идёт непрерывно.
        if (s_cdc_dev) {
            DIAG_LOCK();
            uint32_t now = diag_now_ms();
            uint32_t hist_ts = s_diag.last_hist_ts_ms;
            bool due = acq_watch_resend_due(s_diag.acq_intent, now, s_diag.last_open_ts_ms,
                                            hist_ts, s_diag.last_acq_resend_ts_ms);
            if (due) { s_diag.last_acq_resend_ts_ms = now; s_diag.acq_resend_count++; }
            DIAG_UNLOCK();
            if (due) {
                ESP_LOGW(TAG, "acq watch: no histogram for %u ms with intent=run — resend -sta",
                         (unsigned)(now - hist_ts));
                usb_host_send_text_command("-sta");
            }
        }

        DIAG_LOCK();
        bool sho_quiet = s_sho.cooling && diag_now_ms() - s_sho.last_request < SHO_QUIET_MS;
        DIAG_UNLOCK();
        if (s_cdc_dev && !sho_quiet && spectrum_t1_refresh_due(diag_now_ms())) {
            if (usb_host_send_text_command("-inf") == 0)
                spectrum_t1_mark_refresh_sent();
        }

        if (s_cdc_dev && s_rst_pending) rst_pending_dispatch();   // F-06: досылка и на живом соединении, не только при коннекте
        try_open_device();
        // Keep the original two-second housekeeping cadence. Check complete
        // sweeps more often so a single commit cannot hide a later long gap.
        TickType_t begin = xTaskGetTickCount();
        for (unsigned i = 0; i < 20; ++i) {
            if (__atomic_load_n(&s_teardown_req,__ATOMIC_ACQUIRE)) break;
            sho_tick();
            TickType_t elapsed = xTaskGetTickCount() - begin;
            TickType_t next = pdMS_TO_TICKS((i + 1) * 100);
            if (elapsed < next) vTaskDelay(next - elapsed);
        }
    }
}

void usb_host_cdc_init(void)
{
    s_trace = heap_caps_calloc(1, sizeof(*s_trace), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    shproto_init(&s_rx_packet, s_rx_buf, sizeof(s_rx_buf));
    shproto_init(&s_tx_packet, s_tx_buf, sizeof(s_tx_buf));
    s_tx_mutex = xSemaphoreCreateMutex();
    s_devlog_mutex = xSemaphoreCreateMutex();  // #UI-1
    s_diag_mutex = xSemaphoreCreateMutex();    // #FW-22
    memset(&s_diag, 0, sizeof(s_diag));

    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
        .enum_filter_cb = enum_filter_cb,
    };
    esp_err_t err = usb_host_install(&host_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        return;
    }
    DIAG_LOCK(); s_diag.host_installed = true; DIAG_UNLOCK();  // #FW-22
    ESP_LOGI(TAG, "USB Host library installed");

    // #FW-8: usb_lib и CDC driver ВЫШЕ httpd (prio 5, tskNO_AFFINITY). Иначе при
    // скачивании сегмента httpd-таск секундами крутит flash-read+send на core 0 и
    // голодом душит USB-приём: FTDI FIFO переполняется, chunk-и свипа теряются
    // все ~35-40 c окна выгрузки → 7 строк dur=0 подряд (наблюдение 2026-07-02).
    // WiFi/LWIP (prio 18+) всё равно выше — их не задеваем.
    xTaskCreatePinnedToCore(usb_host_lib_task, "usb_lib", 4096, NULL, 7, NULL, 0);

    const cdc_acm_host_driver_config_t driver_config = {
        // 8192: парсинг info-response (spectrum_process_info_response) идёт в
        // контексте этого таска через data_cb→handle_rx_packet и раньше клал
        // ~3.5 КБ локальных буферов на стек (P1-1). Буфер вынесен в static,
        // плюс расширенный стек убирает остаточный риск переполнения.
        .driver_task_stack_size = 8192,
        .driver_task_priority = 8,   // #FW-8: выше httpd(5) и usb_lib(7)
        .xCoreID = 0,
    };
    err = cdc_acm_host_install(&driver_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cdc_acm_host_install failed: %s", esp_err_to_name(err));
        return;
    }
    DIAG_LOCK(); s_diag.cdc_driver_installed = true; DIAG_UNLOCK();  // #FW-22
    ESP_LOGI(TAG, "CDC-ACM driver installed");

    // #BRIDGE-1: RX-кольцо в INTERNAL RAM (не PSRAM — иммунитет к контеншену шины
    // PSRAM от tcp_tx 256КБ-кольца, тот контеншен = причина "только с TCP-клиентом").
    // 16КБ+1: xStreamBuffer держит 1 байт служебный. Non-DMA internal ~220КБ есть.
    s_rx_ring_storage = heap_caps_malloc(RX_RING_BYTES + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_rx_ring_storage) {
        s_rx_ring = xStreamBufferCreateStatic(RX_RING_BYTES, RX_RING_TRIGGER,
                                              s_rx_ring_storage, &s_rx_ring_struct);
    }
    if (s_rx_ring) {
        // usb_rxw prio 6 core0: ниже CDC(8)/usb_lib(7) — не вытесняет USB-сервис,
        // выше httpd(5) — успевает разгребать кольцо в окне выгрузки сегмента.
        xTaskCreatePinnedToCore(usb_rx_worker, "usb_rxw", 8192, NULL, 6, NULL, 0);
        ESP_LOGI(TAG, "RX ring %d B (internal) + usb_rxw started", RX_RING_BYTES);
    } else {
        // фоллбэк: без кольца data_cb уходит в старый синхронный путь (s_rx_ring==NULL)
        ESP_LOGW(TAG, "RX ring alloc FAILED -> synchronous data_cb fallback");
    }

    xTaskCreatePinnedToCore(usb_connect_task, "usb_conn", 4096, NULL, 2, NULL, 0);
    ESP_LOGI(TAG, "USB Host CDC initialized, waiting for analyzer...");
}

bool usb_host_cdc_is_connected(void)
{
    // #FW-51: handle alone lied for hours after CDC ERROR (bus empty, RX frozen).
    // Require recent RX after a short post-open grace so UI/HB/status never false-green.
    if (!s_cdc_dev) return false;
    DIAG_LOCK();
    uint32_t open_ts = s_diag.last_open_ts_ms;
    uint32_t rx_ts = rx_timestamp_ms();
    DIAG_UNLOCK();
    uint32_t now = diag_now_ms();
    uint32_t open_age = now - open_ts;
    if (open_age < CDC_RX_GRACE_MS) return true;
    if (rx_ts < open_ts) return false;
    return (now - rx_ts) < CDC_RX_STALE_MS;
}

bool usb_host_cdc_reset_begin(void)
{
    if (!s_tx_mutex || xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
    if (s_rx_enabled && s_cdc_dev && !__atomic_load_n(&s_teardown_req, __ATOMIC_ACQUIRE)) return true;
    xSemaphoreGive(s_tx_mutex);
    return false;
}

static int cdc_send_reserved(const uint8_t *data, size_t len, bool manual_sho)
{
    if (manual_sho) trace_event(ST_MANUAL_BEGIN, 0);
    else trace_interrupt(false);  // another command can also elicit "-ok collecting"
    esp_err_t err = cdc_acm_host_data_tx_blocking(s_cdc_dev, data, len, 1000);
    if (manual_sho) trace_event(ST_MANUAL_END, (uint32_t)err);
    DIAG_LOCK();
    s_diag.tx_packets++;
    s_diag.tx_bytes += (uint32_t)len;
    s_diag.last_tx_ts_ms = diag_now_ms();
    s_diag.last_tx_errno = (int32_t)err;
    // Best-effort placeholder — usb_host_send_text_command overwrites with the
    // real text after return. A /api/usb-diag reader may briefly see "pkt".
    if (len >= 4) {
        strncpy(s_diag.last_tx_cmd, "pkt", sizeof(s_diag.last_tx_cmd) - 1);
        s_diag.last_tx_cmd[sizeof(s_diag.last_tx_cmd) - 1] = '\0';
    }
    DIAG_UNLOCK();
    xSemaphoreGive(s_tx_mutex);
    return (err == ESP_OK) ? 0 : -1;
}

int usb_host_cdc_reset_end(const uint8_t *packet, size_t len)
{
    if (packet) return cdc_send_reserved(packet, len, false);
    xSemaphoreGive(s_tx_mutex);
    return -1;
}

static int cdc_send_packet(const uint8_t *data, size_t len, bool manual_sho)
{
    if (!usb_host_cdc_reset_begin()) return -1;
    return cdc_send_reserved(data, len, manual_sho);
}

int usb_host_cdc_send_session(const uint8_t *data, size_t len, uint32_t session)
{
    if (!usb_host_cdc_reset_begin()) return -1;
    if (session != spectrum_usb_session()) {
        xSemaphoreGive(s_tx_mutex);
        return RESET_SUPERSEDED;
    }
    return cdc_send_reserved(data, len, false);
}

int usb_host_cdc_send(const uint8_t *data, size_t len)
{
    return cdc_send_packet(data, len, false);
}

void usb_host_cdc_acq_intent_external(void)
{
    DIAG_LOCK();
    s_diag.acq_intent = ACQ_INTENT_UNKNOWN;
    sho_test_end(&s_sho_test, diag_now_ms());
    s_sho.active = false;
    DIAG_UNLOCK();
}

// Перед CMD_REBOOT от шлюза: если гистограммы шли последние ACQ_WATCH_MS, набор был запущен —
// после перезагрузки прибора сторож должен его вернуть, даже если -sta в эту загрузку платы
// шлюз ещё не отправлял (ревью 14.09, F2).
void usb_host_cdc_acq_intent_device_reboot(void)
{
    DIAG_LOCK();
    uint32_t hist_ts = s_diag.last_hist_ts_ms;
    if (hist_ts != 0 && diag_now_ms() - hist_ts < ACQ_WATCH_MS) s_diag.acq_intent = ACQ_INTENT_RUN;
    DIAG_UNLOCK();
}

void usb_host_cdc_set_raw_rx_cb(usb_raw_rx_cb_t cb)
{
    s_raw_rx_cb = cb;
}

uint32_t usb_host_cdc_rx_errors(void)
{
    portENTER_CRITICAL(&s_rx_diag_mux);
    uint32_t count = s_diag.line_status_errors;
    portEXIT_CRITICAL(&s_rx_diag_mux);
    return count;
}

// #BRIDGE-1: payload-байт потеряно при переполнении RX-кольца (data_cb → ring).
// >0 => usb_rx_worker не успевает разгребать => фикс развязки на пределе. Прямой
// индикатор здоровья буфера под TCP-нагрузкой (валидация Андрея).
uint32_t usb_host_cdc_rx_ring_drops(void)
{
    portENTER_CRITICAL(&s_rx_diag_mux);
    uint32_t count = s_rx_ring_drops;
    portEXIT_CRITICAL(&s_rx_diag_mux);
    return count;
}

// #FW-22: единый снимок под обоими замками, форматирование после их освобождения.
// uptime_ms проставляется в момент чтения (в s_diag не хранится) — по нему клиент судит
// «свежесть» last_*_ts_ms относительно now. Используется endpoint /api/usb-diag (#FW-43).
void usb_host_cdc_diag_snapshot(usb_diag_snapshot_t *out)
{
    if (!out) return;
    DIAG_LOCK();
    portENTER_CRITICAL(&s_rx_diag_mux);
    *out = s_diag;
    portEXIT_CRITICAL(&s_rx_diag_mux);
    portENTER_CRITICAL(&s_trace_mux);
    sho_diag_t obs = sho_diag_snapshot(s_sho_diag, (uint64_t)esp_timer_get_time());
    portEXIT_CRITICAL(&s_trace_mux);
    out->sho_auto_tx_us = obs.tx;
    out->sho_auto_ack_us = obs.ack;
    out->sho_auto_hist_us = obs.hist;
    out->sho_auto_commit_us = obs.commit;
    out->sho_auto_state = sho_diag_name(obs.state);
    sho_test_t test = s_sho_test;
    uint32_t now = diag_now_ms();
    if (test.active && now - test.started >= SHO_TEST_MS) sho_test_end(&test, now);
    out->sho_test_started_ms = test.started;
    out->sho_test_finished_ms = test.finished;
    out->sho_test_hidden_commits = test.hidden;
    out->sho_test_sent_ms = test.sent;
    out->sho_test_active = test.active;
    out->sho_test_cancelled = test.cancelled;
    DIAG_UNLOCK();
    usb_sd14_hex(out->rx_last_first16_hex, out->rx_last_len);
    out->uptime_ms = diag_now_ms();
}

// 1.2.37: см. декларацию в atomspectra.h. Штамп пишет handle_rx_packet под тем же замком, поэтому now >= штампа.
int32_t usb_host_cdc_hist_age_ms(void)
{
    DIAG_LOCK();
    uint32_t now = diag_now_ms();
    uint32_t hist_ts = s_diag.last_hist_ts_ms;
    DIAG_UNLOCK();
    return acq_hist_age_ms(now, hist_ts);
}

// #FW-53: см. декларацию в atomspectra.h. "good" = сумма распознанных типов кадров
// (hist+text+stat+osc+unknown, всё, что дошло до handle_rx_packet — уже валидный CRC),
// "bad" = отброшено по CRC/framing (pkt_bad). Формат строки — по мотивам находки
// внешнего пользователя (автор issue wf-recorder#1): в его кастомной сборке была такая же
// диагностика, у нас сигнал уже был внутри shproto_struct.dropped, просто не считался.
void usb_host_cdc_log_pkt_stats(void)
{
    DIAG_LOCK();
    uint32_t good = s_diag.pkt_hist + s_diag.pkt_text + s_diag.pkt_stat +
                    s_diag.pkt_osc + s_diag.pkt_unknown;
    uint32_t bad  = s_diag.pkt_bad;
    DIAG_UNLOCK();
    ESP_LOGI(TAG, "shproto pkts: %" PRIu32 " good, %" PRIu32 " bad", good, bad);
}

// #FW-43: см. декларацию в atomspectra.h. true = «прибор определился, но не запитан».
// CDC live (usb_host_cdc_is_connected — #FW-51 fresh RX) И FTDI-кадры свежие И с момента
// открытия CDC прошло >6с И за это время НИ одного SHPROTO-пакета.
// #FW-51: when RX itself dies, is_connected() goes false → we return false here (not
// "dead spectrometer"); teardown/reconnect handles that path instead.
bool usb_host_cdc_spectrometer_dead(void)
{
    if (!usb_host_cdc_is_connected()) return false;   // offline / reconnecting → not «мёртвый»
    DIAG_LOCK();
    uint32_t rx_ts    = rx_timestamp_ms();
    uint32_t now      = diag_now_ms();
    uint32_t rx_age   = now - rx_ts;
    uint32_t open_age = now - s_diag.last_open_ts_ms;
    bool silent_since_open = (s_diag.last_shproto_ts_ms < s_diag.last_open_ts_ms);
    DIAG_UNLOCK();
    if (rx_age >= 4000) return false;    // FTDI-кадры не идут → disconnect/watchdog territory
    if (open_age < 6000) return false;   // окно на ответ -inf после (ре)открытия CDC
    return silent_since_open;
}

// #UI-1: JSON-массив текстовых ответов прибора с seq>since:
//   {"lines":[{"seq":N,"text":"..."},...],"next":M}
// Вызывается из httpd-таска (handle_devlog). Текст эскейпится для JSON: " \ → \" \\,
// \n → \\n, \r/\t и непечатные/не-ASCII символы отбрасываются. out должен быть ≥ ~9 КБ.
void usb_host_cdc_devlog_json(uint32_t since, char *out, size_t outsz)
{
    if (!out || outsz < 32) { if (out && outsz) out[0] = '\0'; return; }
    uint32_t next, start;
    if (s_devlog_mutex) xSemaphoreTake(s_devlog_mutex, portMAX_DELAY);
    next = s_devlog_next - 1;                 // последний присвоенный seq (0 если пусто)
    if (s_devlog_mutex) xSemaphoreGive(s_devlog_mutex);

    size_t pos = 0;
    // #60: up_ms — «сейчас» платы в той же шкале, что t у строк; страница считает время приёма как now − (up_ms − t)
    pos += snprintf(out + pos, outsz - pos, "{\"up_ms\":%" PRIu32 ",\"lines\":[", (uint32_t)(esp_timer_get_time() / 1000));
    // окно: только то, что ещё в кольце (последние DEVLOG_RING записей)
    start = since + 1;
    if (next >= DEVLOG_RING && start < next - DEVLOG_RING + 1) start = next - DEVLOG_RING + 1;

    char tmp[DEVLOG_TEXTSZ];
    int emitted = 0;
    for (uint32_t s = start; s <= next && next != 0; s++) {
        int tlen = -1;
        uint32_t tms = 0;
        if (s_devlog_mutex) xSemaphoreTake(s_devlog_mutex, portMAX_DELAY);
        int slot = s % DEVLOG_RING;
        if (s_devlog_seq[slot] == s) {        // ещё не вытеснен
            tlen = s_devlog_len[slot];
            if (tlen > DEVLOG_TEXTSZ - 1) tlen = DEVLOG_TEXTSZ - 1;
            memcpy(tmp, s_devlog_text[slot], tlen);
            tms = s_devlog_ms[slot];
        }
        if (s_devlog_mutex) xSemaphoreGive(s_devlog_mutex);
        if (tlen < 0) continue;

        // запас под объект; если мало места — прекращаем (next всё равно отдадим)
        if (pos + (size_t)tlen * 2 + 72 >= outsz) break;
        pos += snprintf(out + pos, outsz - pos, "%s{\"seq\":%" PRIu32 ",\"t\":%" PRIu32 ",\"text\":\"",
                        emitted ? "," : "", s, tms);
        for (int i = 0; i < tlen && pos + 8 < outsz; i++) {
            unsigned char c = (unsigned char)tmp[i];
            if (c == '"' || c == '\\')      { out[pos++] = '\\'; out[pos++] = c; }
            else if (c == '\n')             { out[pos++] = '\\'; out[pos++] = 'n'; }
            else if (c >= 0x20 && c < 0x7f) { out[pos++] = c; }
            // \r, \t, прочие управляющие/не-ASCII — пропускаем
        }
        pos += snprintf(out + pos, outsz - pos, "\"}");
        emitted++;
    }
    snprintf(out + pos, outsz - pos, "],\"next\":%" PRIu32 "}", next);
}

// #AWF-12: TX-путь БЕЗ гейта авто-считывания калибровки — используется самим
// usb_host_send_text_command (после гейта) и авто-запросом "-cal", чтобы не
// рекурсировать в собственный гейт. Тело — прежний usb_host_send_text_command
// один-в-один (TX SHPROTO-пакета + diag/acq_intent/device_reset учёт).
static int send_text_packet(const char *cmd0, shproto_struct pkt, const uint32_t *retry_gen)
{
    if (!strcmp(cmd0, "-sho")) return cdc_send_packet(pkt.data, pkt.len, true);
    if (cmd_is_device_reset(cmd0)) (void)spectrogram_flush_tail(1200);   // #RST-TAIL
    if (cmd_is_device_reset(cmd0)) return spectrum_reset_send(pkt.data, pkt.len, false, retry_gen);
    int rc = usb_host_cdc_send(pkt.data, pkt.len);
    return rc;
}

static int send_text_command_internal(const char *cmd, const uint32_t *retry_gen)
{
    const char *cmd0 = cmd;  // #FW-43: do not advance cmd before strncpy label
    // pkt_buf[512] on stack; shproto_packet_add_data silently truncates when full
    // (add_escaped checks buf_size) — reject oversize input instead of sending a
    // partial SHPROTO frame. Leave headroom for start/esc/crc/finish (~16 B).
    uint8_t pkt_buf[512];
    size_t in_len = strnlen(cmd, sizeof(pkt_buf) - 16);
    if (cmd[in_len] != '\0') return -1;
    shproto_struct pkt;
    shproto_init(&pkt, pkt_buf, sizeof(pkt_buf));
    shproto_packet_start(&pkt, CMD_TEXT);
    for (size_t i = 0; i < in_len; i++) shproto_packet_add_data(&pkt, (uint8_t)cmd[i]);
    shproto_packet_add_data(&pkt, '\0');
    shproto_packet_complete(&pkt);
    uint32_t cl_seq = cmdlog_glue_record(cmdlog_glue_src_from_task(), cmd, in_len, 1);   // t1: кадр всегда кончается \0
    int rc = send_text_packet(cmd0, pkt, retry_gen);
    cmdlog_glue_result(cl_seq, rc == 0, rc);
    if (rc == 0) {
        DIAG_LOCK();
        strncpy(s_diag.last_tx_cmd, cmd0, sizeof(s_diag.last_tx_cmd) - 1);
        s_diag.last_tx_cmd[sizeof(s_diag.last_tx_cmd) - 1] = '\0';
        s_diag.acq_intent = acq_intent_for_cmd(cmd0, s_diag.acq_intent);
        if (s_diag.acq_intent != ACQ_INTENT_RUN || cmd_is_acq_start(cmd0) ||
            cmd_is_device_reset(cmd0)) s_sho.active = false;
        if (!s_sho.active || !strcmp(cmd0, "-sho")) sho_test_end(&s_sho_test, diag_now_ms());
        if (!strcmp(cmd0, "-sho")) sho_requested(&s_sho, diag_now_ms());
        DIAG_UNLOCK();
    }
    return rc;
}

// #AWF-12: перед КАЖДЫМ стартом набора ("-sta", с параметрами или без —
// cmd_is_acq_start, main/calib_autoread.h) — если калибровка на плате не
// задана (spectrum_calibration_is_missing), принудительно запросить "-cal"
// у прибора. Ответ парсит spectrum_process_info_response() АСИНХРОННО (в
// задаче usb_rxw, см. usb_rx_worker/feed_shproto/handle_rx_packet выше по
// файлу — НЕ callback CDC-драйвера) — здесь НЕ ждём ответа блокирующе, только
// пауза ~100 мс между TX (тот же приём, что между "-rst" и "-sta" выше).
// Гейт против спама (двойной барьер) — calib_autoread_should_request().
// #AWF-12b F3 (release-gate-1.2.28-code.md): это единая точка входа для ПОЧТИ
// всех "-sta" (usb_connect_task reconnect/boot autostart/acq-watch resend,
// web_waterfall.c запись, web_server.c ручная команда и /api-настройки) — но
// НЕ для TCP-моста: tcp_bridge.c::tcp_rx_task шлёт байты клиента (AtomSpectra/
// BecqMoni) СЫРЫМ путём прямо в usb_host_cdc_send(), в обход этой функции —
// намеренно (#TCP-1: прибором управляет внешнее приложение, гейт авто-cal
// и сторож набора не должны туда вмешиваться). "-sta" из TCP-клиента
// калибровку поэтому НЕ запрашивает — это ограничение области функции, а не
// баг моста.
// #AWF-12b F4+F5 (release-gate-1.2.28-code.md): проверка гейта И запись штампа
// — под ОДНИМ DIAG_LOCK (F5: было в двух отдельных секциях, окно между ними
// пускало два конкурентных "-sta" из httpd и usb_conn одновременно — оба
// проходили гейт, уходили два "-cal"). Штамп ставится СРАЗУ при захвате гейта
// (закрывает гонку), а не после TX; если TX не ушёл — откатывается (F4: не
// жечь 30с кулдаун впустую на неудачной попытке). Вызывается ТОЛЬКО когда
// cmd_is_acq_start(cmd) && calib_autoread_needed(калибровка, серийник) уже истинны.
static void usb_host_cdc_calib_autoread_gate(void)
{
    uint32_t now = diag_now_ms();
    bool claimed = false;
    DIAG_LOCK();
    bool prev_was_run = (s_diag.acq_intent == ACQ_INTENT_RUN);
    if (calib_autoread_should_request(prev_was_run, now, s_calib_autoread_last_ms)) {
        s_calib_autoread_last_ms = now;
        claimed = true;
    }
    DIAG_UNLOCK();
    if (!claimed) return;
    // Н-1: калибровка на плате задана (запрос ради серийника) — её не заменять.
    // #59 (1.2.30): при включённой настройке «всегда читать калибровку» коэффициенты прибора применяются и поверх заданной.
    spectrum_calib_set_serial_only(calib_request_serial_only(spectrum_calibration_is_missing(), boot_config_calib_always()));
    if (send_text_command_internal("-cal", NULL) == 0) {
        ESP_LOGI(TAG, "calibration or serial not set -> requesting -cal before -sta");
        vTaskDelay(pdMS_TO_TICKS(100));
    } else {
        spectrum_calib_set_serial_only(false);
        ESP_LOGW(TAG, "calibration or serial not set -> -cal send failed, will retry sooner");
        DIAG_LOCK();
        if (s_calib_autoread_last_ms == now) s_calib_autoread_last_ms = 0;
        DIAG_UNLOCK();
    }
}

int usb_host_send_text_command(const char *cmd)
{
    if (!cmd) return -1;
    // Н-1: ручное «Считать» (-cal из UI/API) применяет калибровку прибора всегда.
    if (strncmp(cmd, "-cal", 4) == 0) spectrum_calib_set_serial_only(false);
    if (cmd_is_acq_start(cmd) &&
        calib_autoread_needed_pref(spectrum_calibration_is_missing(), spectrum_serial_is_missing(), boot_config_calib_always()))
        usb_host_cdc_calib_autoread_gate();
    return send_text_command_internal(cmd, NULL);
}

// #FW-43: UI «Повторить связь» — request teardown on usb_conn task (NOT httpd).
// Direct cdc_teardown() from HTTP caused full board reboot (WiFi drop, uptime reset);
// banner cleared briefly then dead=1 again after boot.
void usb_host_cdc_request_recover(void)
{
    ESP_LOGW(TAG, "CDC recover requested — defer teardown to usb_conn");
    __atomic_store_n(&s_teardown_req, CDC_FAULT_RECOVER, __ATOMIC_RELEASE);
}
