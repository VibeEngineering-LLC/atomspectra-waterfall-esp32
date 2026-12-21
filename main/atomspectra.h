#pragma once

#include <stdint.h>
#include "usb_sd14.h"
#include <stdbool.h>
#include <time.h>
#include "spectrum_epoch.h"   // D2 (K2): spec_epoch_t - пара счётчиков эпохи ответа версии 2

#define SPECTRUM_CHANNELS     8192
#define SPECTRUM_CHUNK_BINS   64
#define SPECTRUM_CHUNKS       (SPECTRUM_CHANNELS / SPECTRUM_CHUNK_BINS)

#define ANALYZER_VID          0x0403
#define ANALYZER_PID          0x6001
#define ANALYZER_BAUD         600000

#define WIFI_SSID_MAX         32
#define WIFI_PASS_MAX         64

#define TCP_BRIDGE_PORT       8234

// #DEDUP-1: единая точка монтирования LittleFS. Раньше дублировалась локальными
// #define в spectrum.c / spectrogram.c / web_server.c.
#define STORAGE_PATH          "/storage"
// #FW-24: сохранённые спектры — в подкаталоге, отделены от calib/current/wf_state
// в корне mount (как /storage/wf у водопада). Все spec_NNNN.bin — здесь.
// (Первопричина пустого списка была НЕ в readdir корня — он исправен — а в
// несовпадении формата пути: save %04d vs list %d. Исправлено в handle_list.)
#define SPEC_DIR              STORAGE_PATH "/spec"
// issue #52: автоматические резервные снимки — свой каталог. Ротация трогает
// только его, ручные spec_NNNN.bin не удаляются никогда.
#define BACKUP_DIR            STORAGE_PATH "/bk"

#define CMD_HISTOGRAM         0x01
#define CMD_OSCILLOSCOPE      0x02
#define CMD_TEXT              0x03
#define CMD_STAT              0x04
#define CMD_REBOOT            0xF3

#define CALIB_COEFFS          5

typedef struct {
    uint32_t bins[SPECTRUM_CHANNELS];
    uint32_t total_counts;
    uint32_t total_time_sec;
    uint16_t cpu_load;
    uint32_t cps;
    uint32_t lost_impulses;
    uint32_t pulse_width;   // #DT-4: суммарная ширина импульсов (отсчёты АЦП), STAT offset 14 — диагностика; в расчёт МВ не идёт (метод BecqMoni)
    float    temperature[3];
    double   calibration[CALIB_COEFFS];
    int      calib_order;
    char     serial_number[64];
    time_t   saved_at;
    bool     valid;
    bool     calib_valid;
} spectrum_data_t;

typedef struct {
    uint8_t  dev;
    uint8_t  version;
    uint16_t rise;
    uint16_t fall;
    uint16_t srise;
    uint16_t sfall;
    uint16_t noise;
    float    freq;
    uint32_t max_integral;
    uint16_t hyst;
    uint8_t  mode;
    uint8_t  step;
    uint32_t time_sec;
    uint8_t  pot;
    float    t1, t2, t3;
    bool     tc_on;
    uint16_t tp;
    bool     valid;
} device_info_t;

typedef struct {
    uint32_t total_counts, total_time_sec, base_time, base_counts, dev_resets, reset_unconfirmed;
    uint16_t cpu_load;
    bool valid;
    device_info_t device;
    const char *reset_delivery;
    bool backup_io_skipped;
} spectrum_status_t;
void spectrum_get_status(spectrum_status_t *out);


typedef void (*usb_raw_rx_cb_t)(const uint8_t *data, size_t len);

void usb_host_cdc_init(void);
// #FW-51: "live USB path" — handle open AND recent FTDI/RX (not handle alone).
// Grace window after open before RX is required. Drives UI/HB/status false-green fix.
bool usb_host_cdc_is_connected(void);
int usb_host_cdc_send_session(const uint8_t *data, size_t len, uint32_t session);
int  usb_host_cdc_send(const uint8_t *data, size_t len);
// Сторож набора: прибором управляет внешний TCP-клиент — намерение шлюза неизвестно.
void usb_host_cdc_acq_intent_external(void);
// Сторож набора: шлюз перезагружает прибор — если набор шёл, после перезагрузки его вернуть.
void usb_host_cdc_acq_intent_device_reboot(void);
void usb_host_cdc_set_raw_rx_cb(usb_raw_rx_cb_t cb);
int  usb_host_send_text_command(const char *cmd);
// #FW-43: force CDC teardown → connect-task reopen (Retry link / silent MCU after hotplug)
void usb_host_cdc_request_recover(void);
// #FW-2/#FW-3: настройки автозапуска/очистки при старте платы. Вызвать ОДИН раз
// ДО usb_host_cdc_init() — флаги применяются однократно при первом USB-коннекте.
void usb_host_cdc_set_autostart(bool autostart_spectrum, bool autostart_waterfall, bool clear_spectrum);
// Н-4/Н-3.3: -rst не дошёл до прибора (Сброс без прибора, отказ USB) — послать его
// на ближайшем коннекте; держится, пока отправка не пройдёт.
void usb_host_cdc_request_rst(void);

// #FIELD-1: три сетевых режима работы платы.
typedef enum {
    NET_MODE_STA = 0,      // Indoor: клиент домашней сети (STA)
    NET_MODE_FIELD_AP,     // Outdoor: полевой AP, полный Web UI
    NET_MODE_SETUP,        // captive setup-портал (свежая плата без конфига)
} net_run_mode_t;

void wifi_manager_init(void);
bool wifi_is_connected(void);
net_run_mode_t wifi_manager_mode(void);   // #FIELD-1: текущий сетевой режим
bool wifi_manager_is_ap_mode(void);        // true для FIELD_AP или SETUP (совместимость)
int  wifi_manager_ap_clients(void);        // #FIELD-6: число STA-клиентов на AP (-1 если не AP)
const char *wifi_manager_ap_ssid(void);    // #FIELD-6: SSID активного AP ("" если STA)
bool wifi_manager_ap_pass_is_default(void);// #SEC-2: пароль AP не менялся (дефолт)
bool wifi_manager_ap_forced(void);         // #FIELD-6: field_ap липкий (ap_mode=1) vs fallback
// AWF-2a (#2): периодическая (main.c tick) попытка вернуться из fallback Field AP
// в STA, когда сохранённый роутер снова виден и HTTP-активность на нём стихла.
void wifi_manager_try_return_to_sta(void);
// AWF-2a доработка: причина последнего блока возврата, для /api/system
// (диагностика зависаний — живой тест 25.09, застревание 10+ мин без следа).
const char *wifi_manager_return_block_reason(void);

bool web_server_init(void);
// N1 (ревью-2): активность — метка ПОСЛЕДНЕГО пользовательского запроса, не
// состояние сокета (main/http_activity_plan.h; упрощено из F1 socket-модели,
// которая держала плату в Field AP вечно при зомби-сокете). threshold_ms —
// обычно WIFI_RETURN_ACTIVITY_QUIET_MS (wifi_return_plan.h).
bool web_server_http_activity_quiet(uint32_t threshold_ms);
// Секунды с последнего пользовательского запроса (для /api/system, справочно).
uint32_t web_server_http_idle_s(void);
// Единственная точка, где запрос СЧИТАЕТСЯ (классификация по URI) —
// вызывается из общего трамплина над uris[] в web_server.c и из choke
// point'ов web_waterfall.c (reg()/h_ws), без правки тел ~70 обработчиков.
void web_server_note_request_activity(const char *uri);

void tcp_bridge_init(void);
bool tcp_bridge_client_connected(void);
// Н-2/Н-5.1: клиент моста подключён и обменивался данными не дольше max_idle_ms назад.
bool tcp_bridge_client_active(uint32_t max_idle_ms);
uint32_t tcp_bridge_dropped_bytes(void);
uint32_t usb_host_cdc_rx_errors(void);  // #TCP-4
uint32_t usb_host_cdc_rx_ring_drops(void);  // #BRIDGE-1: RX-кольцо переполнение
void usb_host_cdc_devlog_json(uint32_t since, char *out, size_t outsz);  // #UI-1

// #FW-22: глубокая диагностика USB Host. Снапшот всех счётчиков/last_* полей
// для endpoint /api/usb-diag. Все поля volatile-снимаются под mutex внутри.
// last_rx_first16 — hex 16 первых байт последнего RX-пакета (для анализа
// line-status/CMD-id при подозрении на не-FTDI устройство или битые кадры).
typedef struct {
    // Host stack
    bool     host_installed;
    bool     cdc_driver_installed;
    uint32_t last_host_event_flags;
    uint32_t host_event_ts_ms;
    // Enum
    uint32_t enum_cb_count;         // раз enum_filter_cb вызывался
    uint16_t last_seen_vid;
    uint16_t last_seen_pid;
    uint8_t  last_seen_class;
    uint8_t  last_seen_subclass;
    uint32_t last_seen_ts_ms;
    uint8_t  bus_devs_now;          // usb_host_device_addr_list_fill сейчас
    // CDC open
    uint32_t open_attempts;
    int32_t  last_open_errno;       // esp_err_t (0 = OK)
    uint32_t last_open_ts_ms;
    bool     cdc_open;              // s_cdc_dev != NULL (handle present; may be stale — see #FW-51)
    // #FW-51: fault / recovery counters (ERROR-without-DISCONNECT + RX watchdog)
    uint32_t cdc_error_count;       // CDC_ACM_HOST_ERROR events handled
    uint32_t rx_watchdog_trips;     // teardowns due to stale RX while handle open
    uint32_t bus_empty_trips;       // teardowns due to bus_devs_now==0 while open
    uint32_t reconnect_ok;          // successful opens after a prior open (reconnects)
    uint8_t  last_fault_reason;     // 0=none 1=disconnect 2=error 3=rx_watchdog 4=bus_empty 5=recover
    uint32_t last_fault_ts_ms;
    // FTDI init (bitmask 6 бит: RESET/SETBAUD/SETDATA/SETFLOW/SETMODEM/RESET_END)
    uint8_t  ftdi_step_ok_mask;
    int32_t  ftdi_last_errno;
    // TX
    uint32_t tx_packets;
    uint32_t tx_bytes;
    uint32_t last_tx_ts_ms;
    int32_t  last_tx_errno;
    char     last_tx_cmd[32];       // "-inf" / "-sta" / "-cal" / "-tc_pot?"
    // RX
    uint32_t rx_cb_count;           // всего data_cb вызовов
    uint32_t rx_bytes;
    uint32_t rx_last_ts_ms;
    uint32_t rx_last_len;
    char     rx_last_first16_hex[48]; // hex-строка 16*2+15 разделителей+NUL
    uint32_t line_status_errors;    // #TCP-4 OE|PE|FE|FIFO
    // Parser
    uint32_t pkt_hist;
    uint32_t pkt_text;
    uint32_t pkt_stat;
    uint32_t pkt_osc;
    uint32_t pkt_unknown;
    uint32_t pkt_bad;               // #FW-53: CRC/framing отброшены (shproto_struct.dropped)
    uint32_t last_shproto_ts_ms;    // #FW-43: ts последнего CRC-валид SHPROTO-пакета (любой тип). Детект «определился, но не запитан».
    // Сторож набора (acq_watch.h): намерение и штамп гистограммы — RX-штамп обновляют и байты статуса FTDI.
    uint32_t last_hist_ts_ms;       // ts последнего пакета CMD_HISTOGRAM
    uint8_t  acq_intent;            // ACQ_INTENT_*: -sta/-sto шлюза; TCP-клиент → UNKNOWN
    uint32_t acq_resend_count;      // сколько раз сторож повторил -sta
    uint32_t last_acq_resend_ts_ms;
    uint32_t sho_auto_count, sho_auto_errors; // automatic TX results, not replies
    uint64_t sho_auto_tx_us, sho_auto_ack_us, sho_auto_hist_us, sho_auto_commit_us;
    const char *sho_auto_state; // static string; temporal observations, not causality
    uint32_t sho_last_ts_ms, sho_last_gap_ms; // most recent automatic attempt
    uint32_t sho_last_commit_ms;              // observed in current CDC session
    uint32_t sho_test_started_ms, sho_test_finished_ms, sho_test_hidden_commits, sho_test_sent_ms;
    bool sho_test_active, sho_test_cancelled;
    // Tasks
    uint32_t drv_task_alive_ts_ms;  // hint через RX cb
    uint32_t conn_task_alive_ts_ms; // отметка из usb_connect_task
    // DMA
    uint32_t dma_free_largest;
    uint32_t dma_free_total;
    // Watermark
    uint32_t uptime_ms;
    usb_sd14_diag_t rx14;
} usb_diag_snapshot_t;

void usb_host_cdc_diag_snapshot(usb_diag_snapshot_t *out);
bool usb_host_cdc_sho_test_start(uint32_t *started_ms, uint32_t *duration_ms);
size_t usb_host_cdc_sho_trace(uint64_t since, char *buf, size_t cap);

// 1.2.37: мс с приёма последней гистограммы (CMD_HISTOGRAM) на момент вызова; -1 — ни одной с загрузки. Штамп и «сейчас» —
// под тем же DIAG_LOCK, что у соседних геттеров (заголовок X-Hist-Age-Ms ответа /api/spectrum.json).
int32_t usb_host_cdc_hist_age_ms(void);

// #FW-53: периодическая строка "shproto pkts: N good, M bad" в serial-лог (тег usb_cdc) —
// диагностика целостности USB CDC-канала прибор<->ESP32 без похода в /api/usb-diag.
void usb_host_cdc_log_pkt_stats(void);

// #FW-43: детект «прибор определился (FTDI '01 60' идёт), но не запитан». Первопричина
// (INC): hotplug в живой USB-хост не даёт физического фронта VBUS 0→5В на плате с жёстко
// разведённым VBUS → осн. домен спектрометра не стартует (лампа off, pkt_hist заморожен),
// а bus-powered FTDI всё равно энумерится и шлёт keep-alive. true = CDC открыт, FTDI-кадры
// свежие, но с момента открытия НИ одного SHPROTO-пакета (прибор молчит даже на -inf).
bool usb_host_cdc_spectrometer_dead(void);

void spectrum_init(void);
// AWF-1 (#3): true, если LittleFS была отформатирована на этой загрузке (F01: только
// неразмеченный раздел, без сигнатуры littlefs) — для /api/status.
bool spectrum_fs_was_formatted(void);
const char *spectrum_fs_state(void);   // F01: "ok" | "formatted" | "mount_failed" | "format_failed"
const char *spectrum_fs_error(void);   // esp_err_to_name() последней ошибки монтирования, "ESP_OK" — нет
void spectrum_process_histogram_chunk(const uint8_t *data, size_t len);
void spectrum_process_stat_packet(const uint8_t *data, size_t len);
// #FW-8: счётчики staging-сборки свипов гистограммы (полных commit / отброшенных
// рваных). drops растёт на каждом свипе, побитом flash-freeze finalize+create.
void spectrum_get_hist_stats(uint32_t *commits, uint32_t *drops);
// #FW-13 фикс №2: регистрация binary-семафора (FreeRTOS SemaphoreHandle_t как void*,
// чтобы не тянуть FreeRTOS в общий заголовок), отдаваемого на каждом коммите свипа —
// маркер начала тихого USB-окна для фазовой привязки flash-записей.
void spectrum_add_commit_listener(void *freertos_binary_sem);
void spectrum_process_info_response(const char *text);
void spectrum_t1_on_cdc_open(uint32_t now_ms);
void spectrum_t1_on_cdc_teardown(void);
bool spectrum_t1_refresh_due(uint32_t now_ms);
void spectrum_t1_mark_refresh_sent(void);
// #DEV-6: ответ на -tc_pot? ("Tcpot [...]") — таблица баз. темп. компенсации,
// НЕ входит в -inf (см. #DOC-3/BUG-AS-08). Хранится сырым текстом для бэкапа.
void spectrum_process_tcpot_response(const char *text);
// Сырые тексты последних ответов -inf / -tc_pot? (байт-в-байт, формат как у
// автосейва MCA.exe) — для /api/settings/backup. *out_seq — монотонный счётчик,
// растёт при каждом новом ответе; используется вызывающим для ожидания свежего
// ответа после отправки команды (сравнить seq до/после).
int spectrum_get_info_raw(char *out, size_t outsz, uint32_t *out_seq);
int spectrum_get_tcpot_raw(char *out, size_t outsz, uint32_t *out_seq);
enum { RESET_STORAGE_ERROR = -101, RESET_FINALIZE_ERROR = -102, RESET_SUPERSEDED = -103, RESET_UNCERTAIN = -104 };
bool usb_host_cdc_reset_begin(void);
int usb_host_cdc_reset_end(const uint8_t *packet, size_t len);
const char *spectrum_reset_delivery(void);
bool spectrum_reset_uncertain(void);
const char *spectrum_restore_status(void);
uint32_t spectrum_usb_session(void);
int spectrum_reset_send_tcp(const uint8_t *packet, size_t len, uint32_t session);
int spectrum_reset_send(const uint8_t *packet, size_t len, bool defer, const uint32_t *retry_gen);
const spectrum_data_t *spectrum_get_current(void);

// #PERF-4: снимок метаданных БЕЗ bins[8192]. Для потребителей, которым нужны
// серийник/калибровка/cps/температура: ~200 Б под SPEC_LOCK вместо 32 КБ.
// Поле bins[] в out НЕ заполняется — не читать его после этого вызова.
bool spectrum_get_meta(spectrum_data_t *out);

// 1.2.39: серийный номер прибора (пустая строка, пока прибор не ответил); для mDNS TXT `sn`.
void spectrum_get_serial(char *out, size_t cap);

// 1.2.36 OPT-1: живое время, с (метод BecqMoni; формула — live_time.h). Одна функция для JSON, XML, N42, SPE.
float spectrum_compute_live_time(const spectrum_data_t *sp);

// #FW-53: счётчики СВИПОВ (не чанков). commits — собрано полных спектров,
// drops — отброшено рваных (разрыв в чанках). pkt_hist в usb-diag считает
// ЧАНКИ гистограммы и в разы больше — это разные величины.
void spectrum_get_sweep_stats(uint32_t *commits, uint32_t *drops);
bool spectrum_get_snapshot(spectrum_data_t *out);
// 1.2.36 H1 (A): снимок для кэша /api/spectrum* без SPEC_LOCK (seqlock, seq_copy.h); не вышло за
// 3 попытки — spectrum_get_snapshot(). Счётчики повторов и запасных путей — /api/system.
bool spectrum_get_snapshot_seq(spectrum_data_t *out);
// D2 (K2): снимок + эпоха {dev_resets, spec_resets} в ОДНОМ окне seqlock (spectrum_epoch.h); запасной путь - оба под одним SPEC_LOCK.
bool spectrum_get_snapshot_epoch_seq(spectrum_data_t *out, spec_epoch_t *ep);
// D2 (K2): boot_id - случайное ненулевое uint32 за загрузку (не NVS). Init один раз в app_main после wifi_manager_init().
void spectrum_boot_id_init(void);
uint32_t spectrum_boot_id(void);
uint32_t spectrum_spec_seq_retry(void);
uint32_t spectrum_spec_seq_fallback(void);
// У-3: снимок + счётчик переноса опоры водопада (под одним локом).
bool spectrum_get_snapshot_wf(spectrum_data_t *out, uint32_t *resync_seq);
// У-2: сколько Reset с боота прибор не выполнил (данные прибора сохранены по таймауту).
uint32_t spectrum_reset_unconfirmed_count(void);
// D1: число секундных интервалов без завершённого коммита свипа с загрузки (sweep_missed.h); для /api/status.
uint32_t spectrum_sweep_missed(void);
// #MON-1: атомарная пара (total_counts, total_time_sec) под коммит-локом —
// для монитора CPS; НЕ копирует 32 КБ bins (в отличие от spectrum_get_snapshot).
// resync_seq (может быть NULL) — счётчик переноса опоры У-3/Н-8.
void spectrum_get_totals(uint32_t *counts, uint32_t *time_sec, uint32_t *resync_seq);
float spectrum_get_t1(void);   // #MX-12: температура T1 прибора, NaN — нет данных
// Only a durable Q may be dispatched automatically.
bool spectrum_reset_mark_undelivered(void);
// Н-Д1: поколение сброса (для досылки -rst) и «тот же сброс ещё не выполнен».
uint32_t spectrum_reset_gen(void);
// 1.2.31: счётчик запросов новой сессии платы (Сброс непустого спектра). Читает main-task.
uint32_t spectrum_session_req(void);
bool spectrum_reset_still_undelivered(uint32_t pending_gen);
// Н-Д2: новый сеанс USB (вызывать в задаче разбора при сбросе RX-пути).
void spectrum_usb_session_bump(void);
const device_info_t   *spectrum_get_device_info(void);
int  spectrum_save_to_flash(void);  // >=0 idx; -1 нет валидного спектра; -2 мало места; -3 ошибка FS (#FW-24)
int  spectrum_load_from_flash(int index, spectrum_data_t *out);
int  spectrum_delete_from_flash(int index);
// 1.2.31: импорт проверенного спектра (spectrum_import_decode) в spec_NNNN.bin. Под http_io_gate.
// >=0 индекс; -2 мало места; -3 ошибка ФС; -4 слоты исчерпаны; -5 писатель flash занят.
int  spectrum_import_to_flash(const spectrum_data_t *sp);

// issue #52: автоматические резервные снимки в BACKUP_DIR.
// Записывает текущий спектр как bk_<sess>_<seq>.bin и удаляет старые, чтобы
// вместе с новым осталось не больше keep. Вызывать ТОЛЬКО под http_io_gate.
//   sess  — номер сессии платы (boot_config_bump_session()),
//   seq   — порядковый номер снимка в сессии (с 1),
//   keep  — X из настроек (>0; 0 означает «выключено» и сюда не доходит).
// 0 при успехе; -1 нет валидного спектра; -2 мало места; -3 ошибка ФС.
// Ротация выполняется ДО записи и её отказ фатален (иначе каталог растёт молча).
// expect_req — spectrum_session_req(), при котором назначен sess; изменился → -5, ничего не записано.
int  spectrum_backup_save(uint32_t sess, uint32_t seq, int keep, uint32_t expect_req);

// Читает снимок по имени файла ("bk_3_12.bin"). 0 при успехе, -1 иначе.
int  spectrum_backup_load(const char *name, spectrum_data_t *out);

// Удаляет снимок по имени файла. 0 при успехе, -1 иначе.
int  spectrum_backup_delete(const char *name);

// Наибольший номер сессии среди снимков в BACKUP_DIR (0, если снимков нет).
// Нужен на старте: NVS может быть стёрт штатным восстановлением IDF
// (nvs_flash_erase при NO_FREE_PAGES), и счётчик сессий начнётся с 1, тогда как
// на flash лежат снимки сессий 7-9. Порядок старшинства ротации — по номеру
// сессии, поэтому новые снимки оказались бы «самыми старыми» и удалялись первыми.
uint32_t spectrum_backup_max_session(void);
void spectrum_set_calibration(const double *coeffs, int order);
void spectrum_save_calibration(void);
void spectrum_load_calibration(void);
// #AWF-12: «калибровка не задана» = невалидна ИЛИ все коэффициенты — точный
// 0.0 (main/calib_autoread.h: calib_is_missing). Снимок читается под SPEC_LOCK.
bool spectrum_calibration_is_missing(void);
bool spectrum_serial_is_missing(void);
// Н-1: true — ближайший ответ -cal применить только как серийник (калибровка платы задана).
void spectrum_calib_set_serial_only(bool serial_only);
// F12/RO1 (release-gate-1.2.28-code-fixes.md:128): счётчик -cal дампов,
// отвергнутых при валидном CRC (все нули/NaN) — калибровка платы не тронута.
uint32_t spectrum_get_calib_reject_seq(void);
void spectrum_autosave(void);
/** #FW-8 F1a: begin sliced quiet-window autosave (tmp file). false = nothing to do.
 *  Also resumes a yielded mid-write (reopens tmp for append). */
bool spectrum_autosave_begin(void);
bool spectrum_autosave_in_progress(void);
/** Write slices until quiet budget exhausted or file complete (rename to current.bin). */
bool spectrum_autosave_pump(void);
/** Request hard cancel from any task (flag only — does not fclose/free). */
void spectrum_autosave_abort(void);        // Сброс прерывает запись. current.bin удаляет reset_impl.
void spectrum_autosave_abort_keep(void);   // П-6: OTA и др. — прервать, current.bin оставить
/** Main-task only: fclose/free/unlink tmp + current.bin after abort(). */
void spectrum_autosave_consume_abort(void);
/** Soft yield: close FP, keep tmp+offset for resume (commit-wait timeout). */
void spectrum_autosave_yield(void);
void spectrum_autosave_note_fail(void);
void spectrum_autosave_note_ok(void);
int  spectrum_autosave_fail_streak(void);
/** 1.2.36 Commit 0: число успешных one-shot записей current.bin с загрузки (наблюдаемость). */
uint32_t spectrum_autosave_writes(void);
/** 1.2.36 P1: число пропущенных (неизменных) одноразовых записей current.bin с загрузки. */
uint32_t spectrum_autosave_skips(void);
/** Seconds since last successful autosave; -1 if never. */
int  spectrum_autosave_age_sec(void);
// Boot only, before starting spectrum producers or readers.
void spectrum_restore_autosave(void);
// AWF-3: восстановить базу (спектр до последнего сброса прибора) из base.bin.
// Вызывать после spectrum_restore_autosave() (нужен смонтированный LittleFS).
void spectrum_restore_base(void);
// #7: наблюдаемость для /api/status.
void spectrum_get_base_info(uint32_t *base_time, uint32_t *base_counts, uint32_t *dev_resets);
// После свёртки требуется совместная запись показаний и базы.
bool spectrum_checkpoint_pending(void);
// Гейт 1.2.29: отказы аллокации с загрузки (heap_caps_register_failed_alloc_callback), main.c.
// cjson_spill — сколько раз узел/буфер cJSON не влез в PSRAM и ушёл во внутреннюю RAM.
void mem_diag_get(uint32_t *n, uint32_t *last_size, uint32_t *last_caps, uint32_t *cjson_spill);
