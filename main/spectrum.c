#include "sd14_trace.h"
#include "atomspectra.h"
#include "calib_autoread.h"  // #AWF-12: calib_is_missing/calib_read_is_success
#include "spectrum_http_cache.h"  // #AWF-12b R5: spectrum_http_cache_invalidate
#include "spectrum_t1.h"
#include "live_time.h"      // 1.2.36 OPT-1: одна формула живого времени
#include "spectrum_calib_meta.h"  // 1.2.36 H12: снимок хвоста для /api/device
#include "autosave_skip_plan.h"   // 1.2.36 P1: пропуск записи неизменного current.bin
#include "spectrum_import_plan.h" // imp_crc32() (host-pure, поточная CRC без массивов)
#include "seq_copy.h"             // 1.2.36 H1: снимок кэша без SPEC_LOCK (seqlock)
#include "spectrum_epoch.h"        // D2 (K2): чистые переходы счётчиков эпохи, boot_id, снимок с эпохой
#include "esp_mac.h"               // D2: esp_read_mac - вход boot_id
#include "esp_random.h"            // D2: esp_random - вход boot_id
#include "esp_rom_sys.h"          // esp_rom_delay_us — ожидание чётного seq
#include "hist_drop_diag.h"
#include "sweep_missed.h"   // D1: счётчик секундных интервалов без коммита свипа
#include "flash_quiet.h"
#include "spectrum_hist_stage.h"
#include "http_io_gate.h"
#include "backup_plan.h"   // issue #52: разбор имени снимка и план ротации
#include "import_tmp_plan.h"  // #AWF-F4: какой файл SPEC_DIR - осиротевший tmp импорта
#include "session_plan.h"   // 1.2.31: Сброс → запрос новой сессии
#include "spectrum_restore_plan.h"  // AWF-1: выбор источника восстановления
#include "spectrum_base_plan.h"     // AWF-3: сброс прибора и слияние база+прибор
#include "ota_busy.h"   // sweep-B задача 2: не стартовать периодический автосейв во время OTA
#include "esp_log.h"
#include <stddef.h>
#include <inttypes.h>
#include "esp_littlefs.h"
#include "esp_partition.h"
#include "storage_mount_plan.h"   // F01: формат только чистого раздела (без сигнатуры littlefs)
#include "esp_timer.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <math.h>
#include <errno.h>      // #FW-58: check unlink() result (issue #24)
#include <sys/stat.h>   // #FW-24: mkdir SPEC_DIR
#include <dirent.h>     // issue #52: обход BACKUP_DIR
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"

static const char *TAG = "spectrum";
#define AUTOSAVE_FILE     STORAGE_PATH "/current.bin"
#define AUTOSAVE_TMP_FILE STORAGE_PATH "/current.bin.tmp"
#define CALIB_FILE        STORAGE_PATH "/calib.bin"
// AWF-3: спектр, накопленный до последнего обнаруженного сброса анализатора.
#define BASE_FILE         STORAGE_PATH "/base.bin"
#define BASE_TMP_FILE     STORAGE_PATH "/base.bin.tmp"
// Метка «Reset был, спектр после него ещё не сохранён» — restore при старте
// её видит и не поднимает ничего, записанного ДО сброса (см. spectrum_reset).
#define RESET_MARK_FILE   STORAGE_PATH "/reset.mark"
#define AUTOSAVE_RESERVE  (1024 * 1024)

typedef struct {
    char serial[64];
    double calibration[CALIB_COEFFS];
    int calib_order;
    uint8_t valid;
} calib_store_t;

static spectrum_data_t s_spectrum;
static device_info_t   s_device_info;
// AWF-1 (#3): LittleFS была отформатирована при этой загрузке (mount без
// format_if_mount_failed не удался) — /api/status обязан показать это явно.
static bool s_fs_formatted;
// P2: определение — у backup_scan() ниже (тот же раздел, тот же DIR/readdir).
static void cleanup_orphan_backup_tmp(void);
static void cleanup_orphan_import_tmp(void);  // #AWF-F4: определение — сразу после cleanup_orphan_backup_tmp()
// AWF-3: определение — у spectrum_restore_autosave() ниже (тот же раздел,
// нужен atomic_write_snapshot).
static void spectrum_base_save(void);
static uint32_t s_t1_session_inf;
static bool     s_t1_refresh_sent;
static uint32_t s_t1_open_ms;

// #DEV-6: сырые тексты последних -inf / -tc_pot? ответов — источник для бэкапа
// настроек (см. spectrum_process_info_response/_tcpot_response).
// #FW-17: -inf с ПУСТЫМ PileUp[] ~404Б, но при реальном наборе таблица PileUp[]
// растёт до 99 элементов (значения-счётчики) → строка -inf ~1.2-1.5 КБ. Прежние
// 700Б молча резали её (store_raw_trimmed) на ~53-м элементе, теряя хвост PileUp[]
// и "PileUpThr N". 2048Б — с запасом на 99 крупных элементов. Tcpot-строка короче,
// ей 700Б хватает (20 пар термокомпенсации ~130Б).
static char     s_info_raw[2048];
static int      s_info_raw_len = 0;
static uint32_t s_info_raw_seq = 0;
static char     s_tcpot_raw[700];
static int      s_tcpot_raw_len = 0;
static uint32_t s_tcpot_raw_seq = 0;

// Защищает s_spectrum от гонки между CDC-таском (писатель) и httpd-таском (читатель).
static SemaphoreHandle_t s_spec_lock;
// 1.2.36 H1 (A): seqlock поверх мьютекса — КАЖДАЯ секция SPEC_LOCK считается пишущей: seq нечётный
// внутри секции, чётный вне. Читатель кэша (spectrum_get_snapshot_seq, seq_copy.h) копирует s_spectrum
// БЕЗ мьютекса и принимает копию, только если seq чётный и не изменился. Барьеры: после seq++ на входе
// (seq стал видим раньше записей данных) и перед seq++ на выходе (записи данных видимы раньше seq).
// seq++ вне if — чётность не зависит от того, создан ли мьютекс (до spectrum_init задача одна).
static volatile uint32_t s_spec_seq;
static uint32_t s_spec_seq_retry;      // повторы копии (seq изменился во время копии), только задача httpd
static uint32_t s_spec_seq_fallback;   // снимков запасным путём под мьютексом (seq_copy вернул false)
#define SPEC_LOCK()   do { if (s_spec_lock) xSemaphoreTake(s_spec_lock, portMAX_DELAY); s_spec_seq++; __sync_synchronize(); } while (0)
#define SPEC_UNLOCK() do { __sync_synchronize(); s_spec_seq++; if (s_spec_lock) xSemaphoreGive(s_spec_lock); } while (0)
// Н-5 (release-gate 1.2.29): файловые операции метки reset.mark — под своим
// мьютексом, НЕ под SPEC_LOCK (#WF-1). Порядок: MARK_LOCK → SPEC_LOCK.
static SemaphoreHandle_t s_mark_lock;
static bool s_mark_present;   // метка на flash (под MARK_LOCK; на старте — одна задача)
static char s_mark_state;     // MARK_DELIVERED / MARK_PENDING (то же)
#define MARK_LOCK()   do { if (s_mark_lock) xSemaphoreTake(s_mark_lock, portMAX_DELAY); } while (0)
#define MARK_UNLOCK() do { if (s_mark_lock) xSemaphoreGive(s_mark_lock); } while (0)

// #WF-1: калибровка изменилась, требуется persist. Взводится под SPEC_LOCK
// (парсер -inf/-cal, set_calibration), гасится в spectrum_save_calibration
// (main loop) — flash-запись больше не выполняется под SPEC_LOCK в CDC/httpd.
static volatile bool s_calib_dirty;
// Н-1: ближайший ответ -cal запрошен только ради серийника (calib_apply_coeffs).
static volatile bool s_cal_serial_only;
// Н-Д3: флаг живёт CAL_SERIAL_ONLY_MS после авто -cal — потерянный или битый ответ не
// должен превращать поздний -cal ПК-программы через мост в «только серийник».
static volatile uint32_t s_cal_serial_only_ms;
#define CAL_SERIAL_ONLY_MS 5000u

// F12/RO1 (release-gate-1.2.28-code-fixes.md:128): бампается КАЖДЫЙ раз, когда
// -cal дал ВАЛИДНЫЙ CRC, но calib_read_is_success() всё равно false (все нули
// или NaN/Inf) — прибор ответил, но откалиброваться нечем, текущая калибровка
// платы НЕ тронута. Монотонный счётчик, не bool: UI (web/service "Считать")
// сверяет значение ДО и ПОСЛЕ своего запроса, а не ловит фронт эдж-кейсом.
static volatile uint32_t s_calib_reject_seq;

// #FW-8: staging-сборка секундного свипа гистограммы. Прибор на 600000 бод шлёт
// ВЕСЬ спектр раз в секунду цепочкой chunk-ов: offset==0 — старт свипа, каждый
// следующий строго продолжает предыдущий, покрытие до 8192 каналов — свип полный
// (официальная спека AtomSpectra, пример приёма histogram). Во время flash erase
// (finalize+create сегмента водопада) кэш замораживал CDC-таск (до XIP из PSRAM,
// P-014; П-3: с XIP кэш не гаснет, staging остаётся защитой от потерь chunk-ов), и часть chunk-ов
// теряется: раньше они писались прямо в s_spectrum.bins, и живой спектр становился
// смесью старых и новых диапазонов каналов → дельта-строка водопада с рваными
// counts/dur («полосы на границах сегментов»). Теперь chunk-и собираются в staging
// (PSRAM) и публикуются в s_spectrum АТОМАРНО только полным свипом; рваный свип
// отбрасывается — живой спектр держит прошлый когерентный снимок. STAT-поля
// (total_time_sec и пр.) публикуются ВМЕСТЕ со свипом: время и counts замерзают/
// движутся синхронно, поэтому dur строк водопада остаётся честным.
// Staging трогает ТОЛЬКО CDC-таск (histogram и STAT приходят из одного feed_shproto)
// — лок на staging не нужен, SPEC_LOCK берётся только на публикацию.
static uint32_t *s_hist_staging;                  // [SPECTRUM_CHANNELS], PSRAM
// AWF-3: база — спектр, накопленный до последнего обнаруженного сброса
// анализатора. Показываемый s_spectrum.bins[i] = s_base_bins[i] + dev_bins[i]
// (dev — текущая накопительная гистограмма прибора, s_hist_staging на коммите).
// Тот же PSRAM-приём, что s_hist_staging (см. spectrum_init).
static uint32_t *s_base_bins;                     // [SPECTRUM_CHANNELS], PSRAM
static uint32_t  s_base_time_sec;
static uint32_t  s_base_total_counts;
static uint32_t  s_dev_resets;                    // #7: счётчик сворачиваний с боота шлюза
static spectrum_hist_stage_t s_hist_stage;        // непрерывность свипа (idle = UINT32_MAX)
static uint32_t  s_reset_gen;                     // AUD-ASW126 #1/#12: httpd Reset
// 1.2.36 P1: CRC+gen последней успешной одноразовой записи current.bin. З-4 (gate pass1): писателей ДВА - spectrum_autosave()
// (задача автосейва, вся структура после записи и снятия метки) и reset_impl (Сброс, have=false под MARK_LOCK перед unlink
// current.bin); синхронизации между ними нет. Обычную гонку закрывает gen (инкремент s_reset_gen до снимка). Остаточное окно: снимок
// ПОСЛЕ reset_state_zero, его rename до unlink(AUTOSAVE_FILE) в reset_impl, затем автосейв ждёт MARK_LOCK -> файл удалён, метка
// снята, s_as_last={true,crc,G+1}, и без прибора следующие автосейвы пропускаются до изменения спектра (на старте поднимется bk_*).
// Нужно вытеснение reset_impl между созданием метки и unlink на всё время записи (~100 мс).
static as_last_t s_as_last;
static uint32_t  s_as_skips;   // 1.2.36 P1: пропущенные (неизменные) одноразовые записи, /api/system autosave_skips
static uint32_t  s_sess_req;   // 1.2.31: запросы новой сессии (Сброс непустого спектра), под SPEC_LOCK
static uint32_t  s_stage_reset_gen;               // снимок gen на offset==0 (CDC)
// AWF-4: момент spectrum_reset() (esp_timer, мкс) — гейт правдоподобности STAT
// на первом коммите после Reset (spectrum_reset_stat_is_plausible).
static int64_t   s_reset_at_us;
// issue #58: гейт AWF-4 взводит только сброс (spectrum_reset/_undelivered); старт платы без
// current.bin — не Reset. Снимается первым опубликованным коммитом.
static spectrum_reset_gate_t s_reset_gate;
static uint32_t  s_reset_unconfirmed;             // У-2: Reset, не выполненный прибором (с боота)
// У-3: +1 на первом коммите после valid=false, если он НЕ подтверждённый сброс
// (старт без current.bin, принятие по таймауту) — водопад переносит опору без строки.
static uint32_t  s_wf_resync_seq;
static uint32_t  s_hist_commits = 0;             // опубликованных полных свипов
static uint32_t  s_hist_drops = 0;                // отброшенных рваных свипов
// D1: секундные интервалы без завершённого коммита свипа (sweep_missed.h). Единственное место отметки - публикация свипа в
// spectrum_process_histogram_chunk (под SPEC_LOCK); читается spectrum_sweep_missed() под тем же замком. Не hist_drop.
static sweep_missed_t s_sweep_missed;
typedef struct {
    uint32_t total_time_sec;
    uint16_t cpu_load;
    uint32_t cps;
    uint32_t lost_impulses;
    uint32_t pulse_width;
    spectrum_stat_tag_t tag;   // fresh/gen (D2)/seq (У-1)/session (Н-1.1) — spectrum_base_plan.h
} stat_stage_t;
static stat_stage_t s_stat_stage;
// Н-1.1: номер сеанса USB, +1 на каждом сбросе RX-пути (spectrum_usb_session_bump, usb_rxw).
static volatile uint32_t s_usb_session;

// #FW-13 фикс №2: слушатели коммита свипа. Полный свип = конец USB-burst и начало
// тихого окна (~0.5 с до следующего свипа) — единственная фаза, где flash-запись
// (до XIP из PSRAM — freeze кэша обоих ядер, П-3) не рвёт приём FTDI (FIFO 256 Б = 4.3 мс @600000 бод).
// Потребители (wf_task — строка водопада, main loop — autosave, monitor_task —
// серия CPS #MON-1) привязывают свои записи к этому окну через binary-семафоры.
// Occupied: main autosave, monitor, wf s_commit_sig, wf s_fs_quiet_sig.
// 6 = 4 used + 2 spare (overflow is silent LOGW; consumer falls back to tick).
#define COMMIT_LISTENERS_MAX 6
static SemaphoreHandle_t s_commit_listeners[COMMIT_LISTENERS_MAX];

void spectrum_add_commit_listener(void *sem)
{
    for (int i = 0; i < COMMIT_LISTENERS_MAX; i++)
        if (!s_commit_listeners[i]) { s_commit_listeners[i] = (SemaphoreHandle_t)sem; return; }
    ESP_LOGW(TAG, "commit listeners full");
}

/* storage mount-state (file scope) */
static storage_state_t s_fs_state = STORAGE_MOUNT_FAILED;
static esp_err_t       s_fs_err   = ESP_ERR_INVALID_STATE;

/* mount: register LittleFS VFS on the "storage" partition */
static int st_mount(void *ctx)
{
    (void)ctx;
    esp_vfs_littlefs_conf_t conf = {
        .base_path             = STORAGE_PATH,
        .partition_label       = "storage",
        .format_if_mount_failed = false,
    };
    esp_err_t ret = esp_vfs_littlefs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LittleFS mount failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

/* signature: read superblock blocks, look for the LittleFS magic */
static storage_sig_t st_signature(void *ctx)
{
    (void)ctx;
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage");
    if (p == NULL) return STORAGE_SIG_UNKNOWN;

    uint8_t *buf = malloc(STORAGE_SB_BLOCK);
    if (buf == NULL) return STORAGE_SIG_UNKNOWN;

    bool any_read_fail = false;
    bool sig_found     = false;

    for (size_t b = 0; b < STORAGE_SB_BLOCKS; b++) {
        esp_err_t r = esp_partition_read(p, b * STORAGE_SB_BLOCK, buf, STORAGE_SB_BLOCK);
        if (r != ESP_OK) {
            any_read_fail = true;
        } else if (storage_block_has_sig(buf, STORAGE_SB_BLOCK)) {
            sig_found = true;
            break;
        }
    }
    free(buf);

    if (sig_found)     return STORAGE_SIG_PRESENT;
    if (any_read_fail) return STORAGE_SIG_UNKNOWN;
    return STORAGE_SIG_ABSENT;
}

/* format: wipe and initialise a blank LittleFS on "storage" */
static int st_format(void *ctx)
{
    (void)ctx;
    ESP_LOGE(TAG, "storage has no LittleFS signature: formatting a blank partition");
    return esp_littlefs_format("storage");
}

/* pause: brief delay between mount/format attempts */
static void st_pause(void *ctx)
{
    (void)ctx;
    vTaskDelay(pdMS_TO_TICKS(500));
}

/* public: drive the mount/signature/format state machine */
static esp_err_t storage_mount(void)
{
    static const storage_mount_ops_t ops = {
        .mount     = st_mount,
        .signature = st_signature,
        .format    = st_format,
        .pause     = st_pause,
    };

    int err = 0;
    s_fs_state     = storage_mount_run(&ops, NULL, &err);
    s_fs_err       = (esp_err_t)err;
    s_fs_formatted = (s_fs_state == STORAGE_FORMATTED);

    if (s_fs_state == STORAGE_MOUNT_FAILED || s_fs_state == STORAGE_FORMAT_FAILED) {
        ESP_LOGE(TAG, "storage unavailable (%s, %s): existing data is kept, running without flash recording",
                 storage_state_str(s_fs_state), esp_err_to_name(s_fs_err));
    }
    return s_fs_err;
}

/* accessors for diagnostics */
const char *spectrum_fs_state(void) { return storage_state_str(s_fs_state); }
const char *spectrum_fs_error(void) { return esp_err_to_name(s_fs_err);     }
void spectrum_init(void)
{
    s_spec_lock = xSemaphoreCreateMutex();
    s_mark_lock = xSemaphoreCreateMutex();
    memset(&s_spectrum, 0, sizeof(s_spectrum));
    memset(&s_device_info, 0, sizeof(s_device_info));
    // #FW-8: 32 КБ staging в PSRAM (пишется из CDC-таска ~130 chunk-ов/с — трафик
    // копеечный). Нет PSRAM → internal heap; нет и его → legacy-путь прямой записи.
    s_hist_staging = heap_caps_malloc(SPECTRUM_CHANNELS * sizeof(uint32_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_hist_staging)
        s_hist_staging = malloc(SPECTRUM_CHANNELS * sizeof(uint32_t));
    if (!s_hist_staging)
        ESP_LOGE(TAG, "hist staging alloc failed — fallback to direct bin writes");
    // AWF-3: та же PSRAM-схема, что у s_hist_staging (32 КБ, тот же трафик —
    // пишется раз в коммит, не каждый chunk). База нулевая, пока
    // spectrum_restore_base() (main.c, после mount) её не заполнит с flash.
    s_base_bins = heap_caps_malloc(SPECTRUM_CHANNELS * sizeof(uint32_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_base_bins)
        s_base_bins = malloc(SPECTRUM_CHANNELS * sizeof(uint32_t));
    if (s_base_bins)
        memset(s_base_bins, 0, SPECTRUM_CHANNELS * sizeof(uint32_t));
    else
        ESP_LOGE(TAG, "base bins alloc failed — AWF-3 base merge disabled");
    spectrum_hist_stage_reset(&s_hist_stage);
    // F01: форматируется только чистый раздел (нет сигнатуры littlefs в блоках 0-1);
    // иначе повтор монтирования и работа без флеш-записи, причина — fs_state/fs_error.
    esp_err_t ret = storage_mount();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LittleFS mount failed: %s", esp_err_to_name(ret));
    } else {
        size_t total = 0, used = 0;
        esp_littlefs_info("storage", &total, &used);
        ESP_LOGI(TAG, "LittleFS: total=%zu used=%zu free=%zu", total, used, total - used);
        if (s_fs_formatted)
            ESP_LOGE(TAG, "LittleFS was reformatted this boot — accumulated data on flash is LOST");
        mkdir(SPEC_DIR, 0777);   // #FW-24: подкаталог сохранённых спектров (отделение от calib/current/wf_state в корне)
        mkdir(BACKUP_DIR, 0777); // issue #52: автоснимки — отдельно от ручных, чтобы ротация их не касалась
        cleanup_orphan_backup_tmp();  // P2: осиротевшие bk_*.bin.tmp после обрыва питания
        cleanup_orphan_import_tmp();  // #AWF-F4: осиротевший spec/import.tmp (обрыв питания при импорте)
    }
}

// AWF-1 (#3): для /api/status — «ФС отформатирована при старте».
bool spectrum_fs_was_formatted(void)
{
    return s_fs_formatted;
}

// AWF-3 доработка (живой тест 25.09): свёртка базы и слияние — ОДНОЙ функцией
// spectrum_base_commit() (main/spectrum_base_plan.h). До фикса fold (по STAT)
// и merge шли раздельно: merge выполнялся ВСЕГДА, а fold — только при свежем
// STAT; на первом коммите после реального сброса без свежего STAT merge
// затирал восстановленный показанный спектр нулевой базой ДО того, как fold
// успевал его сохранить (issue 25.09, база получила 9 вместо 267049).
// spectrum_base_commit() проверяет сброс (по счёту — ВСЕГДА; по времени —
// если STAT свежий) СТРОГО до merge — тот же код, что и host-тест.
static bool commit_fold_and_merge_locked(bool stat_fresh, uint32_t t_new_raw, uint64_t dev_total)
{
    if (!s_base_bins) {
        // Деградация: alloc базы не удался (spectrum_init) — старое прямое
        // зеркалирование прибора без базы, как до AWF-3.
        memcpy(s_spectrum.bins, s_hist_staging, SPECTRUM_CHANNELS * sizeof(uint32_t));
        s_spectrum.total_counts = (uint32_t)dev_total;
        return false;
    }
    spectrum_base_state_t st = { s_base_bins, s_base_time_sec, s_base_total_counts,
                                  s_spectrum.bins, s_spectrum.total_time_sec, s_spectrum.total_counts };
    bool did_reset = spectrum_base_commit(&st, s_hist_staging, (uint32_t)dev_total,
                                           SPECTRUM_CHANNELS, stat_fresh, t_new_raw);
    s_base_time_sec = st.base_time;
    s_base_total_counts = st.base_counts;
    s_spectrum.total_counts = st.shown_counts;
    if (did_reset) spec_epoch_on_fold(&s_dev_resets, &s_reset_gen);   // D2: единственный инкремент s_dev_resets
    return did_reset;
}

static void commit_apply_time_stat_fresh_locked(uint32_t t_new_raw, uint32_t base_now,
                                                uint32_t dev_prev, uint32_t expected)
{
    uint32_t t_new = t_new_raw;
    if (s_spectrum.valid && t_new + 5 >= dev_prev && t_new < expected)
        t_new = expected;
    s_spectrum.total_time_sec = base_now + t_new;
    s_spectrum.cpu_load       = s_stat_stage.cpu_load;
    s_spectrum.cps            = s_stat_stage.cps;
    s_spectrum.lost_impulses  = s_stat_stage.lost_impulses;
    s_spectrum.pulse_width    = s_stat_stage.pulse_width;
    s_stat_stage.tag.fresh = false;
}

static void commit_apply_time_locked(bool stat_fresh, uint32_t t_new_raw, uint32_t base_now,
                                     uint32_t dev_prev, uint32_t expected)
{
    if (stat_fresh)
        commit_apply_time_stat_fresh_locked(t_new_raw, base_now, dev_prev, expected);
    else if (s_spectrum.valid)
        s_spectrum.total_time_sec = base_now + expected;   // STAT потерян
    else
        s_spectrum.total_time_sec = base_now + 1;           // первый коммит без STAT
}

// #FW-12, обобщено на dev-относительное время (dev_prev = shown-база; база
// прибавляется в конце). Тождественно старому поведению при base=0, и
// корректно сразу после сворачивания: dev_prev==0 автоматически. Откат >=5с
// раньше трактовался как рестарт прибора — теперь база сворачивается
// (commit_fold_and_merge_locked), не молча принимается t_new абсолютом.
static void commit_time_locked(bool stat_fresh, uint32_t t_new_raw)
{
    static uint32_t s_drops_at_commit = 0;
    uint32_t drops_delta = s_hist_drops - s_drops_at_commit;
    s_drops_at_commit = s_hist_drops;
    uint32_t base_now = s_base_bins ? s_base_time_sec : 0;
    uint32_t dev_prev = s_spectrum.valid ? (s_spectrum.total_time_sec - base_now) : 0;
    uint32_t expected = dev_prev + 1 + drops_delta;
    commit_apply_time_locked(stat_fresh, t_new_raw, base_now, dev_prev, expected);
}

// Н-7 (release-gate 1.2.29): решение гейта #58 печатается ПОСЛЕ SPEC_UNLOCK —
// UART0 блокирующий, а задача разбора USB под локом не читает кольцо RX (О10).
typedef enum { GATE_LOG_NONE, GATE_LOG_STALE, GATE_LOG_TIMEOUT } gate_log_kind_t;
typedef struct { gate_log_kind_t kind; uint32_t t, elapsed; } gate_log_t;

static void gate_log_emit(const gate_log_t *g)
{
    if (g->kind == GATE_LOG_STALE)
        ESP_LOGW(TAG, "Reset: stale staged STAT (t=%" PRIu32 "s, elapsed=%" PRIu32
                 "s) ignored on first post-reset commit", g->t, g->elapsed);
    else if (g->kind == GATE_LOG_TIMEOUT)
        ESP_LOGW(TAG, "Reset: device did not confirm -rst in %us, its data kept (t=%" PRIu32
                 "s, elapsed=%" PRIu32 "s)", SPECTRUM_RESET_CONFIRM_TIMEOUT_S, g->t, g->elapsed);
}

void spectrum_process_histogram_chunk(const uint8_t *data, size_t len)
{
    if (len < 6) return;
    uint16_t offset = data[0] | (data[1] << 8);
    size_t bin_count = (len - 2) / 4;

    if (!s_hist_staging) {
        // Legacy-путь (staging не выделился): прямая запись с инкрементальным total.
        SPEC_LOCK();
        int64_t delta = 0;
        for (size_t i = 0; i < bin_count && (offset + i) < SPECTRUM_CHANNELS; i++) {
            size_t idx = 2 + i * 4;
            uint32_t v = data[idx] | (data[idx+1] << 8) | (data[idx+2] << 16) | (data[idx+3] << 24);
            delta += (int64_t)v - (int64_t)s_spectrum.bins[offset + i];
            s_spectrum.bins[offset + i] = v;
        }
        s_spectrum.total_counts = (uint32_t)((int64_t)s_spectrum.total_counts + delta);
        s_spectrum.valid = true;
        SPEC_UNLOCK();
        return;
    }

    // #FW-8: сборка свипа в staging. offset==0 — старт нового свипа (официальная
    // спека); разрыв непрерывности = потерянный chunk (flash-freeze) → свип битый.
    // Непрерывность — spectrum_hist_stage_* (тот же код, что host-тест).
    if (offset == 0) {
        hist_drop_diag_note_burst_start();
        SPEC_LOCK();
        s_stage_reset_gen = s_reset_gen;
        SPEC_UNLOCK();
    }
    bool was_ok = s_hist_stage.ok;
    uint32_t exp_before = s_hist_stage.next_offset;
    spectrum_hist_stage_note_chunk(&s_hist_stage, offset, (uint32_t)bin_count);
#if HIST_DROP_DIAG
    if (was_ok && !s_hist_stage.ok) {
        ESP_LOGW(TAG,
                 "histogram gap exp=%" PRIu32 " got=%u filled=%" PRIu32
                 " as=%d wf=%d/%s",
                 exp_before, (unsigned)offset, exp_before,
                 hist_drop_diag_autosave_active() ? 1 : 0,
                 hist_drop_diag_wf_active() ? 1 : 0,
                 hist_drop_diag_wf_tag());
    }
#else
    (void)was_ok;
    (void)exp_before;
#endif
    for (size_t i = 0; i < bin_count && (offset + i) < SPECTRUM_CHANNELS; i++) {
        size_t idx = 2 + i * 4;
        s_hist_staging[offset + i] =
            data[idx] | (data[idx+1] << 8) | (data[idx+2] << 16) | (data[idx+3] << 24);
    }

    if (spectrum_hist_stage_complete(&s_hist_stage, SPECTRUM_CHANNELS)) {
        if (s_hist_stage.ok) {
            // Полный свип: сумма вне лока (staging приватен CDC-таску), публикация
            // атомарно — bins + STAT одним куском, время когерентно counts.
            uint64_t total = 0;
            for (size_t i = 0; i < SPECTRUM_CHANNELS; i++) total += s_hist_staging[i];
            SPEC_LOCK();
            if (s_reset_gen != s_stage_reset_gen) {
                SPEC_UNLOCK();
                s_hist_drops++;
                ESP_LOGW(TAG, "histogram sweep dropped (reset during sweep)");
                spectrum_hist_stage_reset(&s_hist_stage);
                return;
            }
            // AWF-3: свернуть базу (если прибор перезапустился), слить
            // база+свип, обновить время (#FW-12, обобщено на dev-время).
            bool stat_fresh = spectrum_stat_tag_usable(&s_stat_stage.tag, s_usb_session);
            // AWF-4: первый коммит после Reset (valid=false) не имеет
            // prev/expected для сверки — застейдженный STAT старого набора
            // (обычный порядок ИЛИ гонка: пришёл ПОСЛЕ spectrum_reset(), но
            // ДО того как прибор обработал -rst) не может быть правдоподобен
            // относительно реального времени, прошедшего с Reset.
            bool first_valid = !s_spectrum.valid;
            bool reset_confirmed = false;   // У-3: подтверждённый сброс — строка водопада законна
            gate_log_t glog = { GATE_LOG_NONE, 0, 0 };   // Н-7: печать после SPEC_UNLOCK
            if (stat_fresh && first_valid) {
                int64_t now_us = esp_timer_get_time();
                uint32_t elapsed_since_reset_s = (uint32_t)((now_us - s_reset_at_us) / 1000000);
                bool was_armed = s_reset_gate.armed, by_timeout;
                glog.t = s_stat_stage.total_time_sec;
                glog.elapsed = elapsed_since_reset_s;
                if (!spectrum_reset_gate_step(&s_reset_gate, now_us, elapsed_since_reset_s,
                                              s_stat_stage.total_time_sec, s_stat_stage.tag.seq,
                                              s_stat_stage.tag.gen, s_reset_gen, &by_timeout)) {
                    stat_fresh = false;
                    glog.kind = GATE_LOG_STALE;
                } else if (by_timeout) {
                    s_reset_unconfirmed++;
                    glog.kind = GATE_LOG_TIMEOUT;
                } else {
                    reset_confirmed = was_armed;
                }
            }
            // R1 (ревью-3): двусмысленный коммит (без STAT, count не сказал
            // «сброс») — не публикуем, ждём следующего (spectrum_base_plan.h).
            if (s_base_bins &&
                spectrum_base_commit_should_defer((uint32_t)total, s_base_total_counts,
                                                   s_spectrum.total_counts, stat_fresh)) {
                SPEC_UNLOCK();
                gate_log_emit(&glog);
                spectrum_hist_stage_reset(&s_hist_stage);
                return;
            }
            uint32_t t_new_raw = stat_fresh ? s_stat_stage.total_time_sec : 0;
            bool did_reset = commit_fold_and_merge_locked(stat_fresh, t_new_raw, total);
            commit_time_locked(stat_fresh, t_new_raw);
            s_spectrum.valid = true;
            sweep_missed_commit(&s_sweep_missed, (uint32_t)(esp_timer_get_time() / 1000));   // D1: единственная отметка коммита свипа
            if (spectrum_reset_gate_on_publish(&s_reset_gate, first_valid, reset_confirmed))
                s_wf_resync_seq++;             // issue #58 / У-3
            SPEC_UNLOCK();
            gate_log_emit(&glog);
            if (did_reset) spectrum_base_save();   // flash-запись, ВНЕ лока
            s_hist_commits++;
            flash_quiet_note_commit();
            hist_drop_diag_note_commit();
            // #FW-13 фикс №2: сигнал «burst кончился, тихое окно открыто».
            for (int i = 0; i < COMMIT_LISTENERS_MAX; i++)
                if (s_commit_listeners[i]) xSemaphoreGive(s_commit_listeners[i]);
        } else {
            s_hist_drops++;
#if HIST_DROP_DIAG
            ESP_LOGW(TAG,
                     "histogram sweep dropped (gap in chunks), drops=%" PRIu32
                     " ok=%" PRIu32 " dt_commit_ms=%lld dt_as_end_ms=%lld"
                     " as=%d as_to=%d wf=%d/%s",
                     s_hist_drops, s_hist_commits,
                     (long long)hist_drop_diag_ms_since_commit(),
                     (long long)hist_drop_diag_ms_since_autosave_end(),
                     hist_drop_diag_autosave_active() ? 1 : 0,
                     hist_drop_diag_last_wait_timed_out() ? 1 : 0,
                     hist_drop_diag_wf_active() ? 1 : 0,
                     hist_drop_diag_wf_tag());
#else
            ESP_LOGW(TAG, "histogram sweep dropped (gap in chunks), drops=%" PRIu32, s_hist_drops);
#endif
        }
        spectrum_hist_stage_reset(&s_hist_stage);
    }
}

void spectrum_process_stat_packet(const uint8_t *data, size_t len)
{
    if (len < 10) return;
    // #FW-8: STAT — в staging, публикация вместе со свипом гистограммы (когерентность
    // время↔counts для dur строк водопада). Без staging — старый прямой путь.
    if (s_hist_staging) {
        s_stat_stage.total_time_sec = data[0] | (data[1]<<8) | (data[2]<<16) | (data[3]<<24);
        s_stat_stage.cpu_load = data[4] | (data[5] << 8);
        s_stat_stage.cps = data[6] | (data[7]<<8) | (data[8]<<16) | (data[9]<<24);
        if (len >= 14)
            s_stat_stage.lost_impulses = data[10] | (data[11]<<8) | (data[12]<<16) | (data[13]<<24);
        // #DT-4: суммарная ширина импульсов (отсчёты АЦП), STAT offset 14. Диагностика;
        // мёртвое время считается методом BecqMoni (RISE+FALL+1)/F, в расчёт не идёт.
        if (len >= 18)
            s_stat_stage.pulse_width = data[14] | (data[15]<<8) | (data[16]<<16) | (data[17]<<24);
        spectrum_stat_tag_stamp(&s_stat_stage.tag, s_reset_gen, s_usb_session);
        return;
    }
    SPEC_LOCK();
    s_spectrum.total_time_sec = data[0] | (data[1]<<8) | (data[2]<<16) | (data[3]<<24);
    s_spectrum.cpu_load = data[4] | (data[5] << 8);
    s_spectrum.cps = data[6] | (data[7]<<8) | (data[8]<<16) | (data[9]<<24);
    if (len >= 14)
        s_spectrum.lost_impulses = data[10] | (data[11]<<8) | (data[12]<<16) | (data[13]<<24);
    if (len >= 18)
        s_spectrum.pulse_width = data[14] | (data[15]<<8) | (data[16]<<16) | (data[17]<<24);
    SPEC_UNLOCK();
}

// #FW-8: диагностика сборки свипов для /api/spectrum JSON и верификации фикса.
void spectrum_get_hist_stats(uint32_t *commits, uint32_t *drops)
{
    if (commits) *commits = s_hist_commits;
    if (drops)   *drops   = s_hist_drops;
}

// D1: sweep_missed для /api/status - накопленное при коммитах + текущий разрыв с последнего коммита (производное, не хранится).
uint32_t spectrum_sweep_missed(void)
{
    SPEC_LOCK();
    uint32_t n = sweep_missed_read(&s_sweep_missed, (uint32_t)(esp_timer_get_time() / 1000));
    SPEC_UNLOCK();
    return n;
}

// Копирует text (без хвостовых \r\n\пробел) в raw-буфер фиксированного размера,
// бампает seq. Общий хелпер для -inf и -tc_pot? (вызывать ТОЛЬКО под SPEC_LOCK).
static void store_raw_trimmed(const char *text, char *buf, size_t bufsz, int *out_len, uint32_t *out_seq)
{
    size_t n = strlen(text);
    while (n > 0 && (text[n-1] == '\n' || text[n-1] == '\r' || text[n-1] == ' ')) n--;
    if (n >= bufsz) n = bufsz - 1;
    memcpy(buf, text, n);
    buf[n] = '\0';
    *out_len = (int)n;
    (*out_seq)++;
}

void spectrum_process_info_response(const char *text)
{
    // #AWF-12b R5: инвалидировать HTTP-кэш ТОЛЬКО если калибровка реально
    // применилась ниже (calib_read_is_success) — не на каждый -inf/-cal.
    bool calib_updated = false;
    bool calib_rejected = false;   // О10: лог — ПОСЛЕ SPEC_UNLOCK (см. ниже)
    SPEC_LOCK();
    // #BRIDGE-3: этот вход обслуживает ДВА разных ответа прибора — роутер
    // (usb_host_cdc.c) шлёт сюда и -inf (параметры+температура), и -cal (дамп
    // 40 hex-регистров: калибровка+CRC+серийник). Различаем по содержимому:
    // -inf несёт ключ "VERSION ", -cal ключей не содержит. РАНЬШЕ -cal шёл в ту
    // же ветку memset(device_info)+key-парсер → ключей нет → температура и версия
    // обнулялись (симптом «t=0»); серийник брался из lbuf[39] безусловно и при
    // сдвиге строк (склейка под нагрузкой bridge) вставал в FFFFFFFF — в дампе
    // 28 строк FFFFFFFF («пустые» слоты калибровки), любой сдвиг индекса туда попадал.
    bool is_inf = (strstr(text, "VERSION ") != NULL);
    // static: 3 КБ парс-буфера не на стеке CDC-таска (P1-1). Функция целиком
    // выполняется под SPEC_LOCK, единственный путь вызова — безопасно.
    static char lbuf[48][64];
    int lcount = 0;
    const char *lp = text;
    while (*lp && lcount < 48) {
        int li = 0;
        while (*lp && *lp != '\n' && *lp != '\r' && li < 63)
            lbuf[lcount][li++] = *lp++;
        lbuf[lcount][li] = '\0';
        while (*lp == '\n' || *lp == '\r') lp++;
        lcount++;
    }
    // #FW-13: LOGD, не LOGI — функция в CDC-таске, консоль UART0 115200 блокирующая
    // (FTDI FT232R 256 Б FIFO = 4.3 мс при 600000 бод → overflow, gap в chunk-ах).
    ESP_LOGD(TAG, "Info response: %d lines (%s)", lcount, is_inf ? "inf" : "cal");
    // Калибровка: только у -cal (CRC L[0..9]==L[10], ≥40 строк). Для -inf это
    // одна строка (lcount<11) → блок штатно пропускается, калибровку не трогает.
    if (lcount >= 11) {
        char hcat[256] = {0};
        for (int i = 0; i < 10; i++)
            strncat(hcat, lbuf[i], sizeof(hcat) - strlen(hcat) - 1);
        // #CMD-1: прибор считает СТАНДАРТНЫЙ CRC32 (init 0xFFFFFFFF, рефлексия,
        // финальный XOR 0xFFFFFFFF) по ASCII-конкатенации регистров L[0..9].
        // Подтверждено на реальном дампе -cal: CRC32("BFF9A132...00000000")=DF786A7E,
        // совпадает с регистром L[10]. Прежний init=0 без финального XOR давал mismatch.
        uint32_t cc = 0xFFFFFFFF;
        for (int i = 0; hcat[i]; i++) {
            cc ^= (uint8_t)hcat[i];
            for (int j = 0; j < 8; j++) {
                if (cc & 1) cc = (cc >> 1) ^ 0xEDB88320;
                else cc >>= 1;
            }
        }
        cc ^= 0xFFFFFFFF;
        uint32_t ce = (uint32_t)strtoul(lbuf[10], NULL, 16);
        double coeffs[CALIB_COEFFS] = {0};
        for (int c = 0; c < CALIB_COEFFS && (c*2+1) < 10; c++) {
            char pair[128];
            snprintf(pair, sizeof(pair), "%s%s", lbuf[c*2], lbuf[c*2+1]);
            uint64_t raw = strtoull(pair, NULL, 16);
            double val;
            memcpy(&val, &raw, sizeof(val));
            coeffs[c] = val;
        }
        // #AWF-12: «считалась успешно» = CRC ok И не все коэффициенты нулевые
        // И конечные (calib_read_is_success, main/calib_autoread.h; F6 —
        // NaN/Inf тоже "не успех"). CRC-валидный, но нулевой/нечисловой дамп —
        // НЕ перезаписывает текущую калибровку платы (ручное «Считать» тоже).
        // #AWF-12b O2 (release-gate-1.2.28-code.md): CRC передаётся ПАРАМЕТРОМ
        // (cc==ce), а не оборачивающим `if` снаружи — раньше предикат звался
        // ТОЛЬКО с литералом true, ветка crc_ok=false в прошивке не жила, её
        // проверяли одни лишь тесты (мёртвый параметр).
        bool serial_only = false;   // Н-1: флаг гасит только ответ -cal (CRC ok)
        if (!is_inf && cc == ce) {
            serial_only = s_cal_serial_only &&
                (uint32_t)(esp_timer_get_time() / 1000) - s_cal_serial_only_ms < CAL_SERIAL_ONLY_MS;
            s_cal_serial_only = false;
        }
        if (calib_apply_coeffs(calib_read_is_success(cc == ce, coeffs, CALIB_COEFFS), serial_only)) {
            memcpy(s_spectrum.calibration, coeffs, sizeof(coeffs));
            int order = CALIB_COEFFS - 1;
            while (order > 0 && s_spectrum.calibration[order] == 0.0) order--;
            s_spectrum.calib_order = order;
            s_spectrum.calib_valid = true;
            s_calib_dirty = true;   // #WF-1: запись сделает main loop вне SPEC_LOCK
            calib_updated = true;   // #AWF-12b R5: инвалидация кэша после SPEC_UNLOCK
            ESP_LOGI(TAG, "Calibration OK: order=%d", s_spectrum.calib_order);
        } else if (cc != ce) {
            // #FW-13: LOGD — для -inf mismatch штатен (CRC-формат только у -cal),
            // WARN здесь печатался каждые 30 с в CDC-таске (см. комментарий выше).
            ESP_LOGD(TAG, "Calibration CRC mismatch: computed=%08x expected=%08x", (unsigned)cc, (unsigned)ce);
        } else if (serial_only) {
            // Н-1: калибровка платы сохранена, из дампа берётся только серийник (ниже).
        } else {
            s_calib_reject_seq++;   // F12/RO1: под SPEC_LOCK, как весь этот блок
            // О10 (release-gate-firmware-v1.2.28-code.md): сам ESP_LOGW — ПОСЛЕ
            // SPEC_UNLOCK (см. ниже), не здесь: правило :494 (эта функция — в
            // задаче CDC, UART0 115200 блокирующая) запрещает LOGI/LOGW под
            // локом, счётчик выше остаётся под локом как был.
            calib_rejected = true;
        }
    }

    if (!is_inf) {
        // #BRIDGE-3: -cal обновляет ТОЛЬКО серийник (L39), device_info/температуру
        // НЕ трогает и s_info_raw (сырой -inf для бэкапа) не перетирает. Серийник —
        // с проверкой: ровно 8 hex-символов и не «FFFFFFFF» (пустой слот). При
        // сдвиге строк lbuf[39] попадает в блок FFFFFFFF → отбрасываем, прежнее
        // валидное значение сохраняется (серийник больше не «портится» под bridge).
        if (lcount >= 40) {
            const char *sn = lbuf[39];
            size_t sl = strlen(sn);
            bool ok = (sl == 8);
            int fcnt = 0;
            for (size_t i = 0; ok && i < sl; i++) {
                char c = sn[i];
                if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))) ok = false;
                if (c == 'F' || c == 'f') fcnt++;
            }
            if (ok && fcnt != 8) {
                strncpy(s_spectrum.serial_number, sn, sizeof(s_spectrum.serial_number) - 1);
                ESP_LOGI(TAG, "Serial: %s", s_spectrum.serial_number);
            } else {
                ESP_LOGD(TAG, "Serial rejected (misaligned -cal): \"%s\"", sn);
            }
        }
        SPEC_UNLOCK();
        if (calib_updated) spectrum_http_cache_invalidate();  // #AWF-12b R5
        if (calib_rejected)   // О10: WARN вне SPEC_LOCK (правило :494)
            ESP_LOGW(TAG, "Calibration CRC OK but all-zero/non-finite dump - ignored (treated as not set)");
        return;
    }

    // ===== -inf: параметры прибора + температура + версия (серийника не несёт) =====
    // #DEV-6: сырой текст -inf для бэкапа настроек — структурный парсер ниже
    // хранит лишь подмножество полей (POT2/Tco[]/PileUp[]/PileUpThr/Prise/Pfall/
    // TCpot он молча пропускает), бэкап берёт полную строку.
    store_raw_trimmed(text, s_info_raw, sizeof(s_info_raw), &s_info_raw_len, &s_info_raw_seq);
    device_info_t *d = &s_device_info;
    memset(d, 0, sizeof(*d));
    const char *p = text;
    while (*p) {
        while (*p == ' ' || *p == '\n' || *p == '\r') p++;
        if (!*p) break;
        char key[32] = {0};
        int ki = 0;
        while (*p && *p != ' ' && *p != '\n' && ki < 30) key[ki++] = *p++;
        key[ki] = 0;
        while (*p == ' ') p++;
        if (strcmp(key, "DEV") == 0) d->dev = atoi(p);
        else if (strcmp(key, "VERSION") == 0) d->version = atoi(p);
        else if (strcmp(key, "RISE") == 0) d->rise = atoi(p);
        else if (strcmp(key, "FALL") == 0) d->fall = atoi(p);
        else if (strcmp(key, "Srise") == 0) d->srise = atoi(p);
        else if (strcmp(key, "Sfall") == 0) d->sfall = atoi(p);
        else if (strcmp(key, "NOISE") == 0) d->noise = atoi(p);
        else if (strcmp(key, "F") == 0) d->freq = atof(p);
        else if (strcmp(key, "MAX") == 0) d->max_integral = atoi(p);
        else if (strcmp(key, "HYST") == 0) d->hyst = atoi(p);
        else if (strcmp(key, "MODE") == 0) d->mode = atoi(p);
        else if (strcmp(key, "STEP") == 0) d->step = atoi(p);
        else if (strcmp(key, "t") == 0) d->time_sec = atoi(p);
        else if (strcmp(key, "POT") == 0) d->pot = atoi(p);
        else if (strcmp(key, "T1") == 0) d->t1 = spectrum_temp_from_token(p);
        else if (strcmp(key, "T2") == 0) d->t2 = spectrum_temp_from_token(p);
        else if (strcmp(key, "T3") == 0) d->t3 = spectrum_temp_from_token(p);
        else if (strcmp(key, "TC") == 0) d->tc_on = (strncmp(p, "ON", 2) == 0);
        else if (strcmp(key, "TP") == 0) d->tp = atoi(p);
        if (*p == '[') { while (*p && *p != ']') p++; if (*p==']') p++; }
        else { while (*p && *p != ' ' && *p != '\n') p++; }
    }
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (spectrum_t1_hold_active(s_t1_session_inf, now_ms, s_t1_open_ms))
        d->t1 = NAN;   /* до open+5s: T1 не публиковать (в т.ч. reconnect retry) */
    s_t1_session_inf++;
    d->valid = true;
    s_spectrum.temperature[0] = d->t1;
    s_spectrum.temperature[1] = d->t2;
    s_spectrum.temperature[2] = d->t3;
    SPEC_UNLOCK();
    if (calib_updated) spectrum_http_cache_invalidate();  // #AWF-12b R5
}

void spectrum_t1_on_cdc_open(uint32_t now_ms)
{
    SPEC_LOCK();
    s_t1_session_inf = 0;
    s_t1_refresh_sent = false;
    s_t1_open_ms = now_ms;
    s_device_info.t1 = NAN;
    s_spectrum.temperature[0] = NAN;
    SPEC_UNLOCK();
}

void spectrum_t1_on_cdc_teardown(void)
{
    SPEC_LOCK();
    s_cal_serial_only = false;   // Н-Д3: ответ на авто -cal этого сеанса уже не придёт
    s_t1_session_inf = 0;
    s_t1_refresh_sent = false;
    s_t1_open_ms = 0;
    s_device_info.t1 = NAN;
    s_spectrum.temperature[0] = NAN;
    SPEC_UNLOCK();
}

bool spectrum_t1_refresh_due(uint32_t now_ms)
{
    bool due;
    SPEC_LOCK();
    due = (s_t1_session_inf >= 1) && !s_t1_refresh_sent &&
          (now_ms - s_t1_open_ms) >= SPECTRUM_T1_REFRESH_MS;
    SPEC_UNLOCK();
    return due;
}

void spectrum_t1_mark_refresh_sent(void)
{
    SPEC_LOCK();
    s_t1_refresh_sent = true;
    SPEC_UNLOCK();
}
// #DEV-6: ответ на -tc_pot? ("Tcpot [-40 51 -16 45 ...]") — отдельная команда,
// таблица баз. темп. компенсации НЕ входит в -inf (см. #DOC-3/BUG-AS-08).
void spectrum_process_tcpot_response(const char *text)
{
    SPEC_LOCK();
    store_raw_trimmed(text, s_tcpot_raw, sizeof(s_tcpot_raw), &s_tcpot_raw_len, &s_tcpot_raw_seq);
    SPEC_UNLOCK();
}

int spectrum_get_info_raw(char *out, size_t outsz, uint32_t *out_seq)
{
    SPEC_LOCK();
    int n = s_info_raw_len < (int)outsz - 1 ? s_info_raw_len : (int)outsz - 1;
    if (n > 0) memcpy(out, s_info_raw, n);
    out[n] = '\0';
    if (out_seq) *out_seq = s_info_raw_seq;
    SPEC_UNLOCK();
    return n;
}

int spectrum_get_tcpot_raw(char *out, size_t outsz, uint32_t *out_seq)
{
    SPEC_LOCK();
    int n = s_tcpot_raw_len < (int)outsz - 1 ? s_tcpot_raw_len : (int)outsz - 1;
    if (n > 0) memcpy(out, s_tcpot_raw, n);
    out[n] = '\0';
    if (out_seq) *out_seq = s_tcpot_raw_seq;
    SPEC_UNLOCK();
    return n;
}

// Под MARK_LOCK. Содержимое метки — один байт: дошёл ли -rst до прибора (Н-3.3:
// после перезагрузки сброс повторяется только при 'P', иначе стёрли бы набор
// прибора, сделанный ПОСЛЕ сброса). false — создать не удалось (errno сохранён).
#define MARK_DELIVERED 'D'
#define MARK_PENDING   'P'
#define RESET_MARK_TMP RESET_MARK_FILE ".tmp"
static bool reset_mark_create(char state)
{
    // F-03: 'P' — во временный файл и rename поверх: при обрыве питания между созданием
    // файла и записью байта пустая метка читалась бы как 'D' и досылка -rst терялась.
    // Для 'D' потеря безвредна — пишем напрямую, как раньше.
    if (state == MARK_PENDING) {
        FILE *t = fopen(RESET_MARK_TMP, "wb");
        bool tok = t && (fputc(state, t) != EOF);
        if (t) tok = (fclose(t) == 0) && tok;
        if (tok && rename(RESET_MARK_TMP, RESET_MARK_FILE) == 0) {
            s_mark_present = true;
            s_mark_state = MARK_PENDING;
            return true;
        }
        unlink(RESET_MARK_TMP);   // не вышло — прежний способ ниже
    }
    FILE *mark = fopen(RESET_MARK_FILE, "wb");
    if (!mark) return false;
    bool ok = (fputc(state, mark) != EOF);
    ok = (fclose(mark) == 0) && ok;
    s_mark_present = true;    // файл есть, даже если байт не записался
    s_mark_state = ok ? state : MARK_DELIVERED;
    return ok;
}

static void reset_state_zero(void)
{
    SPEC_LOCK();
    if (session_reset_opens(s_spectrum.valid, s_spectrum.total_time_sec)) s_sess_req++;
    spec_epoch_on_user_reset(&s_dev_resets, &s_reset_gen);   // D2: единственный инкремент s_reset_gen
    sweep_missed_forget(&s_sweep_missed);   // D1: пауза до первого свипа после сброса не считается пропуском
    s_reset_at_us = esp_timer_get_time();   // AWF-4: t0 для гейта правдоподобности STAT
    s_reset_gate.armed = true;              // issue #58
    s_reset_gate.reject_since_us = 0;
    memset(s_spectrum.bins, 0, sizeof(s_spectrum.bins));
    s_spectrum.total_counts = 0;
    s_spectrum.total_time_sec = 0;
    s_spectrum.cps = 0;
    s_spectrum.lost_impulses = 0;
    s_spectrum.pulse_width = 0;
    s_spectrum.valid = false;
    if (s_base_bins) memset(s_base_bins, 0, SPECTRUM_CHANNELS * sizeof(uint32_t));
    s_base_time_sec = 0;
    s_base_total_counts = 0;
    SPEC_UNLOCK();
}

static void reset_impl(char mark_state);

void spectrum_reset(void)             { reset_impl(MARK_DELIVERED); }
void spectrum_reset_undelivered(void) { reset_impl(MARK_PENDING); }

static void reset_impl(char mark_state)
{
    // AUD-ASW126 #1/#12: httpd must not fclose autosave FILE* or write s_stage_*.
    // CDC drops an in-flight sweep via s_reset_gen; main consumes abort.
    spectrum_autosave_abort();
    // Метка reset.mark (живой тест 1.2.29): пока её не снял автосейв снимка нового
    // gen, restore при старте не берёт ни current.bin/.tmp, ни bk_* — все они ДО
    // сброса (unlink .tmp отказывает EBUSY, пока порционный автосейв держит его
    // открытым). Н-6: метка и gen++ — ДО удаления файлов (обрыв питания между ними
    // больше не воскрешает спектр); MARK_LOCK держится до конца — снятие метки
    // (reset_mark_clear_if_current) не вклинится между созданием и gen++.
    MARK_LOCK();
    bool mark_ok = reset_mark_create(mark_state);
    reset_state_zero();
    // #FW-58 (issue #24): unlink the already-committed autosave file HERE, not only
    // via the deferred spectrum_autosave_consume_abort() on the next main-loop tick
    // (up to ~60 s, or longer if consume is starved). AUTOSAVE_FILE is the rename()
    // target, distinct from AUTOSAVE_TMP_FILE and from the writer-owned s_as_fp/
    // s_as_snap state — removing it here is metadata-only and does not race the
    // sliced writer. Without this, Reset (handle_reset httpd handler answers
    // "ok":true immediately) followed by a reboot/power cut inside the deferred
    // window left current.bin on flash; spectrum_restore_autosave() at boot then
    // silently resurrected the pre-reset spectrum — the Reset undid itself.
    s_as_last.have = false;   // 1.2.36 P1: current.bin удаляется — следующая запись обязательна
    if (unlink(AUTOSAVE_FILE) != 0 && errno != ENOENT)
        ESP_LOGW(TAG, "Reset: current.bin unlink failed (errno=%d)", errno);
    // F2 (итоговое ревью 25.09): restore_resolve() читает current.bin.tmp как
    // запасной источник, если current.bin негоден (spectrum.c restore_resolve:
    // load_valid_snapshot(AUTOSAVE_TMP_FILE,...)) — Reset обязан удалять ВСЕ
    // файлы, которые читает восстановление, иначе нарезанный tmp, дописанный
    // ДО Reset, переживает Reset и при следующей загрузке «воскрешает»
    // сброшенный спектр (тот же класс, что #FW-58 «Reset undid itself»,
    // другим путём — tmp, а не current.bin).
    if (unlink(AUTOSAVE_TMP_FILE) != 0 && errno != ENOENT)
        ESP_LOGW(TAG, "Reset: current.bin.tmp unlink failed (errno=%d)", errno);
    // AWF-3 (#4): очистка спектра обязана обнулить и базу — иначе первый же
    // коммит после Reset «восстановит» старый спектр через base+dev.
    if (unlink(BASE_FILE) != 0 && errno != ENOENT)
        ESP_LOGW(TAG, "Reset: base.bin unlink failed (errno=%d)", errno);
    // F2: base.bin.tmp — restore не читает его СЕЙЧАС (spectrum_restore_base()
    // проверяет только BASE_FILE, без tmp-фолбэка), но удаляем на случай
    // будущего добавления такого фолбэка и для чистоты (тот же принцип
    // «Reset обязан удалить всё, что могло бы быть прочитано»).
    if (unlink(BASE_TMP_FILE) != 0 && errno != ENOENT)
        ESP_LOGW(TAG, "Reset: base.bin.tmp unlink failed (errno=%d)", errno);
    // Н-3.2: ФС могла быть полна — после удаления файлов место есть.
    if (!mark_ok && !(mark_ok = reset_mark_create(mark_state)))
        ESP_LOGE(TAG, "Reset: reset.mark create failed (errno=%d) — reboot before next autosave "
                 "may restore pre-reset spectrum", errno);
    MARK_UNLOCK();
}

// ВНИМАНИЕ: возвращают сырой указатель на разделяемое состояние БЕЗ лока.
// Допустимо ТОЛЬКО для логов/статуса (отдельные скалярные поля, чтение которых
// атомарно на ESP32). Для согласованного снимка многополевых данных
// (bins[]+total+calib) использовать spectrum_get_snapshot().
const spectrum_data_t *spectrum_get_current(void) { return &s_spectrum; }
const device_info_t   *spectrum_get_device_info(void) { return &s_device_info; }

// 1.2.36 OPT-1: живое время по снимку sp и device_info (одна формула — live_time.h). device_info
// читается без замка, как и раньше в обеих прежних копиях (спека §3 F «не чинить в этом коммите»).
float spectrum_compute_live_time(const spectrum_data_t *sp)
{
    const device_info_t *di = &s_device_info;
    return live_time_calc(sp->total_time_sec, sp->total_counts, sp->lost_impulses,
                          di->valid, di->rise, di->fall, di->freq);
}

// Атомарный снимок спектра под локом — для сетевых читателей (export/spectrum).
// Лок держится только на время memcpy; httpd_resp_send идёт уже по копии.
bool spectrum_get_snapshot(spectrum_data_t *out)
{
    SPEC_LOCK();
    memcpy(out, &s_spectrum, sizeof(*out));
    SPEC_UNLOCK();
    return out->valid;
}

// 1.2.36 H1 (A): снимок для кэша /api/spectrum* без мьютекса (seqlock, seq_copy.h) — приём USB
// (usb_rxw) не ждёт копию 32 КБ. Не вышло за SPEC_SEQ_TRIES — прежний путь под замком.
#define SPEC_SEQ_TRIES 3
static void spec_seq_memcpy(void *d, const void *s, size_t n) { memcpy(d, s, n); }
static void spec_seq_wait(void) { esp_rom_delay_us(200); }   // не vTaskDelay: тик 10 мс
bool spectrum_get_snapshot_seq(spectrum_data_t *out)
{
    if (seq_copy(&s_spec_seq, out, &s_spectrum, sizeof(*out), SPEC_SEQ_TRIES,
                 spec_seq_memcpy, spec_seq_wait, &s_spec_seq_retry))
        return out->valid;
    s_spec_seq_fallback++;
    return spectrum_get_snapshot(out);
}

// D2 (K2): снимок + эпоха в ОДНОМ окне seqlock. Существующие геттеры (spectrum_reset_gen, spectrum_get_base_info) берут SPEC_LOCK отдельно -
// после снимка они дали бы старые бины с новой эпохой (или наоборот); здесь пару читает spec_read_epoch_live ВНУТРИ окна seq.
static void spec_read_epoch_live(spec_epoch_t *o) { o->dev_resets = s_dev_resets; o->spec_resets = s_reset_gen; }
bool spectrum_get_snapshot_epoch_seq(spectrum_data_t *out, spec_epoch_t *ep)
{
    if (spec_epoch_snapshot_seq(&s_spec_seq, out, &s_spectrum, sizeof(*out), ep, spec_read_epoch_live,
                                SPEC_SEQ_TRIES, spec_seq_memcpy, spec_seq_wait, &s_spec_seq_retry))
        return out->valid;
    s_spec_seq_fallback++;
    SPEC_LOCK();   // запасной путь: бины и эпоха под одним замком
    memcpy(out, &s_spectrum, sizeof(*out));
    spec_read_epoch_live(ep);
    SPEC_UNLOCK();
    return out->valid;
}

// D2 (K2): boot_id - один раз за загрузку, RAM, НЕ NVS. Вызывать после wifi_manager_init() (esp_random() даёт истинную случайность при
// работающем Wi-Fi/BT, esp_random.h IDF); MAC и таймер - страховка. 0 заменяется на 1 (spec_boot_id_mix).
static uint32_t s_boot_id;
/* BOOT_ID_BEGIN */
void spectrum_boot_id_init(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    uint32_t mac_lo32 = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) | (uint32_t)mac[5];
    s_boot_id = spec_boot_id_mix(esp_random(), mac_lo32, (uint32_t)esp_timer_get_time());
}
/* BOOT_ID_END */
uint32_t spectrum_boot_id(void) { return s_boot_id; }

uint32_t spectrum_spec_seq_retry(void) { return s_spec_seq_retry; }
uint32_t spectrum_spec_seq_fallback(void) { return s_spec_seq_fallback; }

// У-3: снимок + счётчик переноса опоры под одним локом — иначе водопад может
// увидеть новые данные со старым счётчиком и выдать строку-скачок.
bool spectrum_get_snapshot_wf(spectrum_data_t *out, uint32_t *resync_seq)
{
    SPEC_LOCK();
    memcpy(out, &s_spectrum, sizeof(*out));
    *resync_seq = s_wf_resync_seq;
    SPEC_UNLOCK();
    return out->valid;
}

uint32_t spectrum_reset_unconfirmed_count(void)
{
    SPEC_LOCK(); uint32_t n = s_reset_unconfirmed; SPEC_UNLOCK();
    return n;
}

uint32_t spectrum_reset_gen(void)
{
    SPEC_LOCK(); uint32_t g = s_reset_gen; SPEC_UNLOCK();
    return g;
}

uint32_t spectrum_session_req(void)
{
    SPEC_LOCK(); uint32_t r = s_sess_req; SPEC_UNLOCK();
    return r;
}

bool spectrum_reset_still_undelivered(uint32_t pending_gen)
{
    SPEC_LOCK();
    bool v = spectrum_reset_pending_valid(&s_reset_gate, pending_gen, s_reset_gen);
    SPEC_UNLOCK();
    return v;
}

// Н-Д2: новый сеанс USB — в задаче разбора (usb_rxw) при сбросе RX-пути, то есть в
// той же задаче, что ставит штамп STAT: хвост кольца старого сеанса уже выброшен.
void spectrum_usb_session_bump(void)
{
    SPEC_LOCK(); s_usb_session++; SPEC_UNLOCK();
}

// #MON-1: атомарная пара (total_counts, total_time_sec) под тем же SPEC_LOCK,
// каким защищена публикация коммита свипа. Дешёвая альтернатива
// spectrum_get_snapshot() для потребителей раз-в-секунду (монитор CPS):
// не копирует 32 КБ bins на каждый тик.
void spectrum_get_totals(uint32_t *counts, uint32_t *time_sec, uint32_t *resync_seq)
{
    SPEC_LOCK();
    if (counts)     *counts     = s_spectrum.total_counts;
    if (time_sec)   *time_sec   = s_spectrum.total_time_sec;
    if (resync_seq) *resync_seq = s_wf_resync_seq;   // Н-8: перенос опоры монитора
    SPEC_UNLOCK();
}

// 1.2.39: серийный номер прибора для mDNS TXT `sn` (пустая строка — прибор ещё не ответил). Короткий замок, без логов.
void spectrum_get_serial(char *out, size_t cap)
{
    if (!out || cap == 0) return;
    SPEC_LOCK();
    strncpy(out, s_spectrum.serial_number, cap - 1);
    SPEC_UNLOCK();
    out[cap - 1] = '\0';
}

// #MX-12 (1.2.31): температура T1 прибора для кольца мониторинга (NaN — нет данных)
float spectrum_get_t1(void)
{
    SPEC_LOCK();
    float t = s_spectrum.temperature[0];
    SPEC_UNLOCK();
    return t;
}

bool spectrum_reset_mark_undelivered(void)
{
    MARK_LOCK(); bool p = s_mark_present && s_mark_state == MARK_PENDING; MARK_UNLOCK();
    return p;
}

// 1.2.31: первая свободная «дырка» 0..9998 → индекс, в path — её имя; -4 = все 9999 слотов заняты (path при этом не
// годится для записи: держит имя последнего проверенного файла, #FW-59). Общий поиск для «Сохранить» и импорта фона.
static int spec_find_free_slot(char *path, size_t cap)
{
    for (int idx = 0; idx < 9999; idx++) {
        snprintf(path, cap, "%s/spec_%04d.bin", SPEC_DIR, idx);
        FILE *f = fopen(path, "r");
        if (!f) return idx;
        fclose(f);
    }
    return -4;
}

int spectrum_save_to_flash(void)
{
    spectrum_data_t *snap = malloc(sizeof(*snap));
    if (!snap) return -3;
    SPEC_LOCK();
    if (!s_spectrum.valid) { SPEC_UNLOCK(); free(snap); return -1; }  // #FW-24: нет валидного спектра
    s_spectrum.saved_at = time(NULL);
    memcpy(snap, &s_spectrum, sizeof(*snap));
    SPEC_UNLOCK();

    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);
    if (total - used < AUTOSAVE_RESERVE + sizeof(spectrum_data_t)) {
        ESP_LOGW(TAG, "Save rejected: free=%zu < reserve=%d", total - used, AUTOSAVE_RESERVE);
        free(snap);
        return -2;
    }
    char path[64];
    int idx = spec_find_free_slot(path, sizeof(path));   // 1.2.31: общий поиск слота с импортом (было: цикл здесь же)
    FILE *f;
    // #FW-59 (задача #3/Codeaudit P1): idx==9999 значит слоты 0..9998 заняты —
    // цикл выше НЕ выполнил тело для idx=9999 (условие while сработало раньше),
    // поэтому `path` всё ещё держит имя ПОСЛЕДНЕГО проверенного файла (spec_9998.bin).
    // Без этой проверки следующий fopen(path,"wb") молча перезаписал бы
    // spec_9998.bin, а вызывающему вернулся бы idx=9999 — имя файла и
    // сообщённый индекс разошлись бы, спектр по факту потерян.
    if (idx < 0) {      // spec_find_free_slot: -4 = слоты исчерпаны (тот же результат, что давал idx >= 9999)
        ESP_LOGE(TAG, "Save rejected: spec_XXXX.bin slots exhausted (0..9998 all taken)");
        free(snap);
        return -4;
    }
    f = fopen(path, "wb");
    if (!f) { ESP_LOGE(TAG, "Cannot create %s", path); free(snap); return -3; }
    size_t wr = fwrite(snap, sizeof(*snap), 1, f);
    int fc = fclose(f);
    if (wr != 1 || fc != 0) {
        ESP_LOGE(TAG, "Write to %s failed (wr=%zu fc=%d), removing", path, wr, fc);
        remove(path);
        free(snap);
        return -3;
    }
    ESP_LOGI(TAG, "Saved spectrum to %s (%" PRIu32 " counts)", path, snap->total_counts);
    free(snap);
    return idx;
}

// Приводит поля, прочитанные С ФЛЕША, в заведомо безопасный вид. Потребители
// (экспорт xml/csv/spe/json) ходят по calibration[] до calib_order включительно,
// не проверяя границу: повреждённая ячейка LittleFS с calib_order=1000 дала бы
// чтение далеко за массивом из CALIB_COEFFS элементов. Совпадение размера файла
// со структурой (проверяется у вызывающих) целостности ПОЛЕЙ не гарантирует.
static void sanitize_loaded(spectrum_data_t *out)
{
    if (out->calib_order < 0 || out->calib_order >= CALIB_COEFFS) {
        if (out->calib_valid)
            ESP_LOGW(TAG, "loaded spectrum: calib_order=%d out of range, calibration dropped",
                     out->calib_order);
        out->calib_order = 0;
        out->calib_valid = false;
    }
    out->serial_number[sizeof(out->serial_number) - 1] = '\0';  // строка из файла
}

// ─── issue #52: автоматические резервные снимки ───────────────────────────────
// Решение «какие файлы удалить» вынесено в host-тестируемый backup_plan.c; здесь
// только ввод-вывод. Вся функция работает под http_io_gate (держит вызывающий).

// P2: осиротевшие bk_*.bin.tmp (обрыв питания между fopen(tmp) и rename в
// atomic_write_snapshot) — backup_parse_name их не видит (".bin.tmp" != ".bin"),
// поэтому ни ротация, ни restore их никогда не тронут; чистим раз на старте.
// Путь восстанавливаем из РАЗОБРАННЫХ чисел, не из d_name (%s до 255 Б) —
// иначе -Werror=format-truncation (тот же приём, что web_server.c:654).
static bool cleanup_one_backup_tmp(const char *name)
{
    size_t len = strlen(name);
    if (len < 5 || strcmp(name + len - 4, ".tmp") != 0) return false;
    char stripped[64];
    if (len - 4 >= sizeof(stripped)) return false;
    memcpy(stripped, name, len - 4);
    stripped[len - 4] = '\0';
    backup_id_t id;
    if (!backup_parse_name(stripped, &id)) return false;
    char path[88];
    snprintf(path, sizeof(path), "%s/" BACKUP_NAME_FMT ".tmp", BACKUP_DIR, id.sess, id.seq);
    return remove(path) == 0;
}

static void cleanup_orphan_backup_tmp(void)
{
    DIR *dir = opendir(BACKUP_DIR);
    if (!dir) return;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL)
        if (cleanup_one_backup_tmp(de->d_name)) n++;
    closedir(dir);
    if (n > 0) ESP_LOGW(TAG, "backup: removed %d orphaned tmp file(s) at boot", n);
}

// #AWF-F4: spec/import.tmp (spectrum_import_to_flash -> atomic_write_snapshot) остаётся при обрыве
// питания между fopen(tmp) и rename; листинг его не видит (имя не spec_*). Решение — import_tmp_is_orphan();
// путь строим из константы, не из d_name.
static void cleanup_orphan_import_tmp(void)
{
    DIR *dir = opendir(SPEC_DIR);
    if (!dir) return;
    bool found = false;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL)
        if (import_tmp_is_orphan(de->d_name)) found = true;
    closedir(dir);
    if (found && remove(SPEC_DIR "/" IMPORT_TMP_NAME) == 0)
        ESP_LOGW(TAG, "import: removed orphaned import.tmp at boot");
}

// Собирает идентификаторы снимков каталога. Возвращает число найденных, либо -1
// при ошибке открытия каталога. Файлы, не подходящие под шаблон (в т.ч. чужие
// .bak), пропускаются и в ротацию не попадают.
static int backup_scan(backup_id_t *out, int cap)
{
    DIR *dir = opendir(BACKUP_DIR);
    if (!dir) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        backup_id_t id;
        if (!backup_parse_name(de->d_name, &id)) continue;
        if (n < cap) out[n] = id;
        n++;                       // считаем и сверх cap — вызывающий увидит переполнение
    }
    closedir(dir);
    return n;
}

// P2 (второе независимое ревью 9453113): атомарная запись spectrum_data_t —
// общий хелпер для autosave (current.bin) и резервных снимков (bk_*.bin).
// tmp_path обязан быть уникален для вызывающего. true при успехе; при любой
// неудаче tmp_path подчищен (unlink), final_path не тронут.
static bool atomic_write_snapshot(const char *tmp_path, const char *final_path,
                                  const spectrum_data_t *data)
{
    unlink(tmp_path);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) return false;
    size_t wr = fwrite(data, sizeof(*data), 1, f);
    int cl = fclose(f);
    if (wr != 1 || cl != 0) { unlink(tmp_path); return false; }
    if (rename(tmp_path, final_path) != 0) { unlink(tmp_path); return false; }
    return true;
}

// 1.2.31 импорт фона: sp уже проверен spectrum_import_decode(); вызывать под http_io_gate (как «Сохранить»).
// Запись атомарная (tmp+rename) под flash_quiet_writer_lock, как у снимков; имя tmp не начинается с spec_ — листинг его не видит.
// >=0 индекс; -2 мало места; -3 ошибка ФС; -4 слоты исчерпаны; -5 писатель flash занят.
int spectrum_import_to_flash(const spectrum_data_t *sp)
{
    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);
    if (total - used < AUTOSAVE_RESERVE + sizeof(spectrum_data_t)) {
        ESP_LOGW(TAG, "Import rejected: free=%zu < reserve=%d", total - used, AUTOSAVE_RESERVE);
        return -2;
    }
    if (!flash_quiet_writer_lock(flash_quiet_writer_lock_ticks())) return -5;
    char path[64];
    int idx = spec_find_free_slot(path, sizeof(path));
    if (idx >= 0 && !atomic_write_snapshot(SPEC_DIR "/" IMPORT_TMP_NAME, path, sp)) idx = -3;
    flash_quiet_writer_unlock();
    if (idx >= 0) ESP_LOGI(TAG, "Imported spectrum to %s (%" PRIu32 " counts)", path, sp->total_counts);
    return idx;
}

int spectrum_backup_save(uint32_t sess, uint32_t seq, int keep, uint32_t expect_req)
{
    if (keep <= 0) return -1;

    // Место проверяем ПЕРВЫМ делом: при заполненном разделе отказ должен стоить
    // одного вызова esp_littlefs_info, а не malloc(33 КБ) + SPEC_LOCK + обход
    // каталога на каждой безнадёжной попытке (планировщик повторяет раз в тик).
    size_t total = 0, used = 0;
    esp_littlefs_info("storage", &total, &used);
    if (total - used < AUTOSAVE_RESERVE + sizeof(spectrum_data_t)) {
        ESP_LOGW(TAG, "backup rejected: free=%zu < reserve=%d", total - used, AUTOSAVE_RESERVE);
        return -2;
    }

    // Снимок берём ДО ротации: если спектра нет, удалять старые незачем.
    spectrum_data_t *snap = malloc(sizeof(*snap));
    if (!snap) return -3;
    SPEC_LOCK();
    if (!s_spectrum.valid) { SPEC_UNLOCK(); free(snap); return -1; }
    if (!session_snap_current(s_sess_req, expect_req)) { SPEC_UNLOCK(); free(snap); return -5; }  // Сброс после решения: снимок нового объекта не под старым номером
    s_spectrum.saved_at = time(NULL);
    memcpy(snap, &s_spectrum, sizeof(*snap));
    SPEC_UNLOCK();

    // Сериализация писателей LittleFS: тот же лок, что берут autosave, калибровка
    // и запись сегментов водопада. Без него снимок может уйти на flash РЯДОМ с
    // записью сегмента — а лок ровно для этого и заведён (flash_quiet.h).
    // Держим только вокруг файлового ввода-вывода, без ожиданий коммита внутри.
    if (!flash_quiet_writer_lock(pdMS_TO_TICKS(200))) {
        free(snap);
        return -4;                      // занято другим писателем — повторим позже
    }

    // Ротация до записи — освобождаем место под новый файл.
    //
    // Массивы static, а не на стеке: 2 × 40 × 8 Б = 640 Б, а main-task, откуда
    // приходит планировщик, имеет самый маленький стек среди задач с флеш-вводом
    // (CONFIG_ESP_MAIN_TASK_STACK_SIZE=3584 против 8192 у httpd), причём
    // CONFIG_COMPILER_STACK_CHECK_MODE_NONE — переполнение не поймалось бы.
    // Гонки нет: функция вызывается только под flash_quiet_writer_lock (взят выше),
    // который сериализует всех писателей LittleFS.
    static backup_id_t have[BACKUP_KEEP_MAX * 2];
    static backup_id_t del[BACKUP_KEEP_MAX * 2];
    int n = backup_scan(have, (int)(sizeof(have) / sizeof(have[0])));
    if (n < 0) {
        // Каталога нет (первый снимок после обновления прошивки) — создаём.
        if (mkdir(BACKUP_DIR, 0777) != 0 && errno != EEXIST) {
            ESP_LOGE(TAG, "backup: cannot create %s (errno=%d)", BACKUP_DIR, errno);
            flash_quiet_writer_unlock();
            free(snap);
            return -3;
        }
        n = 0;
    }
    if (n > (int)(sizeof(have) / sizeof(have[0]))) {
        ESP_LOGW(TAG, "backup: %d snapshots, scan capped at %d", n,
                 (int)(sizeof(have) / sizeof(have[0])));
        n = (int)(sizeof(have) / sizeof(have[0]));
    }
    int ndel = backup_rotate_plan(have, n, keep, del, (int)(sizeof(del) / sizeof(del[0])));
    if (ndel < 0) {
        ESP_LOGE(TAG, "backup: rotate plan refused (n=%d keep=%d)", n, keep);
        flash_quiet_writer_unlock();
        free(snap);
        return -3;
    }
    int nfail = 0;
    for (int i = 0; i < ndel; i++) {
        char p[80];
        snprintf(p, sizeof(p), "%s/" BACKUP_NAME_FMT, BACKUP_DIR, del[i].sess, del[i].seq);
        if (remove(p) != 0) {
            nfail++;
            ESP_LOGW(TAG, "backup: cannot remove %s (errno=%d)", p, errno);
        } else {
            ESP_LOGI(TAG, "backup: rotated out %s", p);
        }
    }
    if (nfail > 0 && ndel - nfail == 0) {
        // Ни один файл не удалён, хотя план требовал: место под новый снимок не
        // освободилось. Пишем — каталог вырастет сверх keep; молчать нельзя,
        // иначе рост выглядел бы как «ротация работает».
        ESP_LOGE(TAG, "backup: rotation removed nothing of %d planned — dir will exceed keep=%d",
                 ndel, keep);
    }

    // P2: tmp+rename (atomic_write_snapshot) — обрыв питания портит только
    // tmp, боевое имя bk_<sess>_<seq>.bin либо целое, либо отсутствует;
    // обрезанный файл под боевым именем раньше навсегда занимал слот ротации.
    char path[80], tmp_path[88];
    snprintf(path, sizeof(path), "%s/" BACKUP_NAME_FMT, BACKUP_DIR, sess, seq);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (!atomic_write_snapshot(tmp_path, path, snap)) {
        ESP_LOGE(TAG, "backup: write %s failed (errno=%d)", path, errno);
        flash_quiet_writer_unlock();
        free(snap);
        return -3;
    }
    flash_quiet_writer_unlock();
    ESP_LOGI(TAG, "backup: saved %s (%" PRIu32 " counts, %" PRIu32 "s, keep=%d, rotated=%d)",
             path, snap->total_counts, snap->total_time_sec, keep, ndel);
    free(snap);
    return 0;
}

int spectrum_backup_load(const char *name, spectrum_data_t *out)
{
    backup_id_t id;
    if (!out || !backup_parse_name(name, &id)) return -1;   // защита от "../" и мусора
    char path[80];
    snprintf(path, sizeof(path), "%s/" BACKUP_NAME_FMT, BACKUP_DIR, id.sess, id.seq);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t rd = fread(out, 1, sizeof(*out), f);
    fclose(f);
    if (rd != sizeof(*out)) return -1;
    sanitize_loaded(out);      // те же гарантии, что и для ручных spec_NNNN.bin
    return 0;
}

uint32_t spectrum_backup_max_session(void)
{
    DIR *dir = opendir(BACKUP_DIR);
    if (!dir) return 0;
    uint32_t max_sess = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        backup_id_t id;
        if (!backup_parse_name(de->d_name, &id)) continue;
        if (id.sess > max_sess) max_sess = id.sess;
    }
    closedir(dir);
    return max_sess;
}

int spectrum_backup_delete(const char *name)
{
    backup_id_t id;
    if (!backup_parse_name(name, &id)) return -1;
    char path[80];
    snprintf(path, sizeof(path), "%s/" BACKUP_NAME_FMT, BACKUP_DIR, id.sess, id.seq);
    if (remove(path) != 0) return -1;
    ESP_LOGI(TAG, "backup: deleted %s", path);
    return 0;
}
// ─── конец issue #52 ──────────────────────────────────────────────────────────

int spectrum_load_from_flash(int index, spectrum_data_t *out)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/spec_%04d.bin", SPEC_DIR, index);
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t rd = fread(out, 1, sizeof(*out), f);
    fclose(f);
    if (rd != sizeof(*out)) return -1;
    sanitize_loaded(out);
    return 0;
}

// #WF-1: флеш-запись калибровки вынесена из-под SPEC_LOCK и из CDC/httpd-тасков.
// Парсер -inf/-cal (CDC-таск) и spectrum_set_calibration (httpd) лишь взводят
// s_calib_dirty под SPEC_LOCK; фактическую запись на LittleFS (freeze кэша
// обоих ядер) делает main loop (10-с тик) ВНЕ лока — SPEC_LOCK не держится
// на время flash-операции и приём USB не останавливается.
// Вызывать БЕЗ SPEC_LOCK (берёт его сам для снапшота).
void spectrum_save_calibration(void)
{
    if (!s_calib_dirty) return;
    /* Rare dirty flag — still freeze LittleFS; only write in quiet if USB live. */
    if (usb_host_cdc_is_connected() && !flash_quiet_can_start_slice())
        return;
    calib_store_t st = {0};
    SPEC_LOCK();
    if (!s_spectrum.calib_valid) { s_calib_dirty = false; SPEC_UNLOCK(); return; }
    strncpy(st.serial, s_spectrum.serial_number, sizeof(st.serial) - 1);
    memcpy(st.calibration, s_spectrum.calibration, sizeof(st.calibration));
    st.calib_order = s_spectrum.calib_order;
    st.valid = 1;
    s_calib_dirty = false;
    SPEC_UNLOCK();
    if (!flash_quiet_writer_lock(pdMS_TO_TICKS(200))) {
        SPEC_LOCK(); s_calib_dirty = true; SPEC_UNLOCK();
        return;
    }
    FILE *f = fopen(CALIB_FILE, "wb");
    if (!f) {
        flash_quiet_writer_unlock();
        SPEC_LOCK(); s_calib_dirty = true; SPEC_UNLOCK();
        return;
    }
    size_t wr = fwrite(&st, sizeof(st), 1, f);
    if (fclose(f) != 0 || wr != 1) {
        flash_quiet_writer_unlock();
        ESP_LOGE(TAG, "Calibration write failed (wr=%zu)", wr);
        SPEC_LOCK(); s_calib_dirty = true; SPEC_UNLOCK();
        return;
    }
    flash_quiet_writer_unlock();
    ESP_LOGI(TAG, "Calibration saved for '%s'", st.serial);
}

void spectrum_set_calibration(const double *coeffs, int order)
{
    SPEC_LOCK();
    for (int i = 0; i <= order && i < CALIB_COEFFS; i++)
        s_spectrum.calibration[i] = coeffs[i];
    for (int i = order + 1; i < CALIB_COEFFS; i++)
        s_spectrum.calibration[i] = 0.0;
    s_spectrum.calib_order = order;
    s_spectrum.calib_valid = true;
    ESP_LOGI(TAG, "Manual calibration set: order=%d c0=%.6g c1=%.6g", order,
             s_spectrum.calibration[0], s_spectrum.calibration[1]);
    s_calib_dirty = true;   // #WF-1: запись сделает main loop вне SPEC_LOCK
    SPEC_UNLOCK();
    spectrum_http_cache_invalidate();  // #AWF-12b R5: POST /api/calibration
}

void spectrum_load_calibration(void)
{
    FILE *f = fopen(CALIB_FILE, "rb");
    if (!f) return;
    calib_store_t st = {0};
    size_t rd = fread(&st, 1, sizeof(st), f);
    fclose(f);
    if (rd != sizeof(st) || !st.valid) return;
    // #AWF-12b R6 (release-gate-1.2.28-code-rc2.md): st.serial — сырые байты
    // файла, терминатор не гарантирован; ниже идёт strncpy И "%s" — обрезаем
    // ДО первого использования (иначе на битом файле чтение за буфером).
    st.serial[sizeof(st.serial) - 1] = 0;
    // #AWF-12b F13 (release-gate-1.2.28-code.md, вне диффа #AWF-12, но питает
    // тот же предикат): calib_order с флеша не проверялся — потребители
    // (JSON/N42/CSV экспорт, web_server.c/spectrum_http_cache.c/spectrogram.c)
    // ходят по calibration[i] до calib_order включительно без своей проверки
    // границы. Повреждённый calib.bin с calib_order вне [0,CALIB_COEFFS)
    // давал бы чтение за массивом. Тот же приём, что sanitize_loaded()
    // (spectrum.c) — для пути восстановления спектра.
    if (!calib_order_in_range(st.calib_order, CALIB_COEFFS)) {
        ESP_LOGW(TAG, "Calibration file: calib_order=%d out of range, dropped", st.calib_order);
        return;
    }
    // #AWF-12b R6: NaN/Inf в файле (дамп до F6, либо порча) — тем же
    // предикатом, что автосчитывание с прибора (calib_autoread.h). Держим
    // прежнюю калибровку платы, а не битую; JSON иначе печатает "nan"/"inf".
    if (calib_coeffs_any_nonfinite(st.calibration, CALIB_COEFFS)) {
        ESP_LOGW(TAG, "Calibration file: non-finite coefficient, dropped");
        return;
    }
    SPEC_LOCK();
    memcpy(s_spectrum.calibration, st.calibration, sizeof(st.calibration));
    s_spectrum.calib_order = st.calib_order;
    s_spectrum.calib_valid = true;
    if (st.serial[0] && !s_spectrum.serial_number[0])
        strncpy(s_spectrum.serial_number, st.serial, sizeof(s_spectrum.serial_number) - 1);
    SPEC_UNLOCK();
    spectrum_http_cache_invalidate();  // #AWF-12b R5: загрузка calib.bin при старте
    ESP_LOGI(TAG, "Calibration loaded: order=%d serial='%s'", st.calib_order, st.serial);
}

// #AWF-12: снимок под SPEC_LOCK для чистого предиката calib_is_missing()
// (main/calib_autoread.h) — точка входа гейта авто-считывания -cal перед
// -sta (main/usb_host_cdc.c: usb_host_send_text_command).
bool spectrum_calibration_is_missing(void)
{
    double coeffs[CALIB_COEFFS];
    bool valid;
    SPEC_LOCK();
    memcpy(coeffs, s_spectrum.calibration, sizeof(coeffs));
    valid = s_spectrum.calib_valid;
    SPEC_UNLOCK();
    return calib_is_missing(coeffs, CALIB_COEFFS, valid);
}

// BUG-AS-03: серийник приходит только из полного дампа -cal; пока он пуст,
// автосчитывание перед -sta повторяется и при заданной калибровке.
void spectrum_calib_set_serial_only(bool serial_only)
{
    s_cal_serial_only_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_cal_serial_only = serial_only;
}

bool spectrum_serial_is_missing(void)
{
    SPEC_LOCK();
    bool missing = s_spectrum.serial_number[0] == '\0';
    SPEC_UNLOCK();
    return missing;
}

// F12/RO1: монотонный счётчик отвергнутых -cal дампов (CRC ok, но нули/NaN) —
// см. s_calib_reject_seq выше. /api/device отдаёт его как есть, страница
// сравнивает "до" и "после" своего запроса, а не полагается на фронт.
uint32_t spectrum_get_calib_reject_seq(void)
{
    uint32_t v;
    SPEC_LOCK();
    v = s_calib_reject_seq;
    SPEC_UNLOCK();
    return v;
}

/* #FW-8 residual F1a: sliced LittleFS autosave across post-commit quiet windows. */
static spectrum_data_t *s_as_snap;
static FILE *s_as_fp;
static size_t s_as_off;
static size_t s_as_total;
static int s_as_slices;
static int64_t s_as_t0;
static int s_as_fail_streak;
static int64_t s_as_last_ok_us;
static uint32_t s_as_writes;   // 1.2.36 Commit 0: успешные one-shot записи current.bin (наблюдаемость, /api/system autosave_writes)
static volatile bool s_as_abort;
static volatile bool s_as_abort_unlink;   // П-6: abort от Сброса — удалить и current.bin

static uint32_t s_as_snap_gen;   // s_reset_gen на момент снимка порционного автосейва

// Метку RESET_MARK_FILE снимает только сохранённый снимок, сделанный ПОСЛЕ
// последнего Reset (gen совпал); под MARK_LOCK — как её создание в spectrum_reset
// (Н-5: файловая операция вне SPEC_LOCK, под ним только чтение gen).
static void reset_mark_clear_if_current(uint32_t snap_gen)
{
    MARK_LOCK();
    SPEC_LOCK();
    bool current = (snap_gen == s_reset_gen);
    SPEC_UNLOCK();
    if (current && s_mark_present) {
        if (unlink(RESET_MARK_FILE) == 0 || errno == ENOENT) {
            s_mark_present = false;
            ESP_LOGI(TAG, "reset.mark cleared: post-reset spectrum saved");
        } else {
            ESP_LOGW(TAG, "reset.mark unlink failed (errno=%d), retry on next autosave", errno);
        }
    }
    MARK_UNLOCK();
}

static void autosave_cleanup_failed(void)
{
    if (s_as_fp) { fclose(s_as_fp); s_as_fp = NULL; }
    unlink(AUTOSAVE_TMP_FILE);
    if (s_as_snap) { free(s_as_snap); s_as_snap = NULL; }
    s_as_off = s_as_total = 0;
    s_as_slices = 0;
}

void spectrum_autosave_note_fail(void)
{
    if (s_as_fail_streak < 1000000) s_as_fail_streak++;
}

void spectrum_autosave_note_ok(void)
{
    s_as_fail_streak = 0;
    s_as_last_ok_us = esp_timer_get_time();
}

uint32_t spectrum_autosave_writes(void)
{
    return s_as_writes;
}

uint32_t spectrum_autosave_skips(void)
{
    return s_as_skips;
}

int spectrum_autosave_fail_streak(void)
{
    return s_as_fail_streak;
}

int spectrum_autosave_age_sec(void)
{
    if (s_as_last_ok_us <= 0) return -1;
    int64_t age = (esp_timer_get_time() - s_as_last_ok_us) / 1000000;
    if (age < 0) return -1;
    if (age > 86400 * 365) return (int)(86400 * 365);
    return (int)age;
}

bool spectrum_autosave_in_progress(void)
{
    return s_as_abort || s_as_snap != NULL || s_as_fp != NULL;
}

void spectrum_autosave_abort_keep(void)
{
    s_as_abort = true;
    if (s_as_snap || s_as_fp)
        ESP_LOGW(TAG, "autosave abort requested (consume on main)");
}

// П-6 (release-gate 1.2.29): current.bin удаляет только abort от Сброса; OTA и
// одноразовый автосейв (main.c) прерывают запись, НЕ трогая сохранённый спектр.
void spectrum_autosave_abort(void)
{
    s_as_abort_unlink = true;
    spectrum_autosave_abort_keep();
}

void spectrum_autosave_consume_abort(void)
{
    if (!s_as_abort) return;
    s_as_abort = false;
    bool unlink_main = s_as_abort_unlink;
    s_as_abort_unlink = false;
    if (s_as_snap || s_as_fp)
        ESP_LOGW(TAG, "autosave aborted mid-write (tmp discarded)");
    autosave_cleanup_failed();
    // #FW-58 (issue #24): check the result instead of logging unconditional success.
    // ENOENT is the expected/common case now that spectrum_reset() already unlinks
    // synchronously — not an error. Any other errno means current.bin is still on
    // flash and this pass will NOT retry (s_as_abort is already cleared above), so
    // it must be visible, not silently claimed as done.
    if (!unlink_main)
        return;
    s_as_last.have = false;   // 1.2.36 P1: current.bin удаляется
    if (unlink(AUTOSAVE_FILE) == 0)
        ESP_LOGI(TAG, "autosave consume: current.bin unlinked");
    else if (errno != ENOENT)
        ESP_LOGW(TAG, "autosave consume: current.bin unlink failed (errno=%d)", errno);
}

void spectrum_autosave_yield(void)
{
    if (!s_as_snap) return;
    if (s_as_fp) {
        fflush(s_as_fp);
        fclose(s_as_fp);
        s_as_fp = NULL;
    }
    ESP_LOGI(TAG, "autosave yielded (off=%zu/%zu, tmp kept)", s_as_off, s_as_total);
}

bool spectrum_autosave_begin(void)
{
#if HIST_DROP_E1_NO_AUTOSAVE
    ESP_LOGI(TAG, "autosave skipped (HIST_DROP_E1_NO_AUTOSAVE)");
    return false;
#endif
    // Доп. наблюдение (verify-awf4-2026-09-27.md:262, sweep-B задача 2): OTA
    // (ручная ИЛИ GitHub) держит ota_busy занятым на весь приём -- не начинать
    // НИ новый цикл (s_as_snap==NULL), НИ возобновление после yield здесь:
    // оба пути открывают/пишут AUTOSAVE_TMP_FILE и дерутся с OTA-записью за
    // flash/шину. Уже открытый до начала OTA цикл прерывается отдельно --
    // spectrum_autosave_abort_keep() из handle_ota_locked() (П-6).
    if (ota_busy_is_busy()) {
        ESP_LOGI(TAG, "autosave begin skipped: OTA in progress");
        return false;
    }
    if (s_as_abort) {
        spectrum_autosave_consume_abort();
        return false;
    }
    /* Resume after yield: reopen tmp for append, keep snap/offset. */
    if (s_as_snap && s_as_fp) return true;
    if (s_as_snap && !s_as_fp) {
        if (usb_host_cdc_is_connected() && !flash_quiet_can_start_slice())
            return false;
        if (!http_io_gate_try_enter())
            return false;
        if (!flash_quiet_writer_lock(flash_quiet_writer_lock_ticks())) {
            http_io_gate_leave();
            return false;
        }
        sd14_set_phase(SD14_AS_OPEN);
        FILE *f = fopen(AUTOSAVE_TMP_FILE, "ab");
        if (!f) {
            flash_quiet_writer_unlock();
            http_io_gate_leave();
            ESP_LOGE(TAG, "Autosave tmp reopen failed");
            return false;
        }
        flash_quiet_writer_unlock();
        http_io_gate_leave();
        s_as_fp = f;
        return true;
    }
    /* fopen/unlink of tmp can take 100–160 ms — only in post-commit quiet. */
    if (usb_host_cdc_is_connected() && !flash_quiet_can_start_slice())
        return false;
    spectrum_data_t *snap = malloc(sizeof(*snap));
    if (!snap) return false;
    SPEC_LOCK();
    if (!s_spectrum.valid) { SPEC_UNLOCK(); free(snap); return false; }
    memcpy(snap, &s_spectrum, sizeof(*snap));
    s_as_snap_gen = s_reset_gen;
    SPEC_UNLOCK();

    if (!http_io_gate_try_enter()) {
        free(snap);
        return false;
    }
    if (!flash_quiet_writer_lock(flash_quiet_writer_lock_ticks())) {
        http_io_gate_leave();
        free(snap);
        return false;
    }
    unlink(AUTOSAVE_TMP_FILE);
    sd14_set_phase(SD14_AS_OPEN);
    int64_t t_open0 = esp_timer_get_time();
    FILE *f = fopen(AUTOSAVE_TMP_FILE, "wb");
    int64_t open_us = esp_timer_get_time() - t_open0;
    flash_quiet_writer_unlock();
    http_io_gate_leave();
    if (!f) {
        ESP_LOGE(TAG, "Autosave tmp open failed");
        free(snap);
        return false;
    }
#if HIST_DROP_I2_SPLIT_TIMING || HIST_DROP_DIAG
    ESP_LOGI(TAG, "autosave begin open_us=%lld bytes=%zu",
             (long long)open_us, sizeof(*snap));
#else
    (void)open_us;
#endif
    s_as_snap = snap;
    s_as_fp = f;
    s_as_off = 0;
    s_as_total = sizeof(*snap);
    s_as_slices = 0;
    s_as_t0 = esp_timer_get_time();
    return true;
}

void spectrum_autosave_pump(void)
{
    if (s_as_abort) {
        spectrum_autosave_consume_abort();
        return;
    }
    if (!s_as_fp || !s_as_snap) return;

    /* Dedicated quiet window for close/rename once payload is fully written. */
    if (s_as_off >= s_as_total) {
        if (!flash_quiet_can_start_slice()) return;
        if (!http_io_gate_try_enter()) return;
        if (!flash_quiet_try_slice(pdMS_TO_TICKS(50))) {
            http_io_gate_leave();
            return;
        }
        sd14_set_phase(SD14_AS_COMMIT);
        fflush(s_as_fp);
        if (fclose(s_as_fp) != 0) {
            s_as_fp = NULL;
            flash_quiet_writer_unlock();
            http_io_gate_leave();
            ESP_LOGE(TAG, "autosave fclose failed");
            autosave_cleanup_failed();
            return;
        }
        s_as_fp = NULL;
        if (rename(AUTOSAVE_TMP_FILE, AUTOSAVE_FILE) != 0) {
            flash_quiet_writer_unlock();
            http_io_gate_leave();
            ESP_LOGE(TAG, "autosave rename failed");
            autosave_cleanup_failed();
            return;
        }
        flash_quiet_writer_unlock();
        http_io_gate_leave();
        s_as_last.have = false;   // 1.2.36 P1: current.bin записан порционным путём — CRC последней одноразовой записи устарел
        reset_mark_clear_if_current(s_as_snap_gen);
        int64_t total_us = esp_timer_get_time() - s_as_t0;
        ESP_LOGI(TAG, "autosave complete slices=%d total_us=%lld",
                 s_as_slices, (long long)total_us);
        free(s_as_snap);
        s_as_snap = NULL;
        s_as_off = s_as_total = 0;
        s_as_slices = 0;
        spectrum_autosave_note_ok();
        return;
    }

    /* At most a few slices per quiet window; require erase-cliff headroom. */
    while (s_as_off < s_as_total) {
        if (s_as_abort) {
            spectrum_autosave_consume_abort();
            return;
        }
        if (!flash_quiet_can_start_slice()) break;
        if (!http_io_gate_try_enter()) break;
        if (!flash_quiet_try_slice(pdMS_TO_TICKS(50))) {
            http_io_gate_leave();
            break;
        }

        size_t chunk = FLASH_QUIET_SLICE_BYTES;
        if (chunk > s_as_total - s_as_off) chunk = s_as_total - s_as_off;

        int64_t t0 = esp_timer_get_time();
        sd14_set_phase(SD14_AS_WRITE);
        size_t n = fwrite((const uint8_t *)s_as_snap + s_as_off, 1, chunk, s_as_fp);
        int64_t dt = esp_timer_get_time() - t0;
        flash_quiet_writer_unlock();
        http_io_gate_leave();
        if (n != chunk) {
            ESP_LOGE(TAG, "autosave slice fwrite failed off=%zu n=%zu", s_as_off, n);
            autosave_cleanup_failed();
            return;
        }
        s_as_off += n;
        s_as_slices++;
#if HIST_DROP_DIAG
        ESP_LOGI(TAG, "autosave slice n=%zu off=%zu/%zu dt_us=%lld rem_us=%lld",
                 n, s_as_off, s_as_total, (long long)dt,
                 (long long)flash_quiet_remaining_us());
#else
        (void)dt;
#endif
        /* One slice that burned the guard → wait for next commit. */
        if (!flash_quiet_can_start_slice()) break;
    }
}

void spectrum_autosave(void)
{
#if HIST_DROP_E1_NO_AUTOSAVE
    ESP_LOGI(TAG, "autosave skipped (HIST_DROP_E1_NO_AUTOSAVE)");
    return;
#endif
    if (s_as_abort)
        spectrum_autosave_consume_abort();
    // sweep-B задача 2: тот же гейт, что и в spectrum_autosave_begin() --
    // "force one-shot" путь (main.c:212, offline/fail_streak>=5) не должен
    // стартовать во время OTA либо.
    if (ota_busy_is_busy()) {
        ESP_LOGI(TAG, "autosave (one-shot) skipped: OTA in progress");
        return;
    }
    /* One-shot full write — safe when USB analyzer is silent/disconnected
     * (no 1 Hz burst). Used by offline path and as I2 timing baseline. */
    spectrum_data_t *snap = malloc(sizeof(*snap));
    if (!snap) return;
    SPEC_LOCK();
    if (!s_spectrum.valid) { SPEC_UNLOCK(); free(snap); return; }
    memcpy(snap, &s_spectrum, sizeof(*snap));
    uint32_t snap_gen = s_reset_gen;
    SPEC_UNLOCK();

    // 1.2.36 P1: байты снимка те же, что в последней успешной записи этим путём, и Сброса не было -> файл равен RAM.
    // С-1 (gate pass1): пропуск сам повторяет снятие reset.mark (неудачный unlink иначе не повторялся бы никогда).
    uint32_t snap_crc = imp_crc32((const uint8_t *)snap, sizeof(*snap), 0);
    if (autosave_skip_step(&s_as_last, snap_crc, snap_gen, reset_mark_clear_if_current)) {
        free(snap);
        spectrum_autosave_note_ok();
        s_as_skips++;
        ESP_LOGI(TAG, "autosave skipped: unchanged");
        return;
    }
    if (!http_io_gate_try_enter()) {
        free(snap);
        spectrum_autosave_note_fail();
        return;
    }
    // P2 (второе независимое ревью 9453113): тот же atomic_write_snapshot,
    // что и spectrum_backup_save() — не копия. Обрыв питания портит только
    // tmp; current.bin остаётся прежним и годным для восстановления.
    // #FW-8 I2 split-timing диагностика (open/write/close us, HIST_DROP_DIAG,
    // default OFF) вместе с этим убрана — измеряла именно инлайновый путь,
    // который здесь больше не существует; при необходимости меряется заново
    // снаружи atomic_write_snapshot() (esp_timer_get_time() вокруг вызова).
    if (!atomic_write_snapshot(AUTOSAVE_TMP_FILE, AUTOSAVE_FILE, snap)) {
        ESP_LOGE(TAG, "Autosave write failed (errno=%d)", errno);
        s_as_last.have = false;   // 1.2.36 P1: отказ записи — состояние файла неизвестно
        http_io_gate_leave();
    } else {
        http_io_gate_leave();
        reset_mark_clear_if_current(snap_gen);
        spectrum_autosave_note_ok();
        s_as_writes++;
        s_as_last = (as_last_t){ true, snap_crc, snap_gen };
    }
    free(snap);
}

// Перебор уже отсканированного списка have[0..n-1] от самого нового к самому
// старому (backup_newest_index); побитый кандидат пропускается молча.
static bool restore_from_latest_backup_scanned(backup_id_t *have, int n, spectrum_data_t *out)
{
    while (n > 0) {
        int idx = backup_newest_index(have, n);
        if (idx < 0) break;
        char name[40];
        snprintf(name, sizeof(name), BACKUP_NAME_FMT, have[idx].sess, have[idx].seq);
        if (spectrum_backup_load(name, out) == 0 && out->valid) {
            ESP_LOGW(TAG, "Restored autosave from backup %s: %" PRIu32 " counts, %" PRIu32 "s",
                     name, out->total_counts, out->total_time_sec);
            return true;
        }
        ESP_LOGW(TAG, "backup restore: %s unreadable, trying next", name);
        have[idx] = have[n - 1];
        n--;
    }
    return false;
}

// Читает файл целиком в *out; true только если размер точен и valid==true —
// тот же критерий, что и раньше для current.bin, теперь общий для main/tmp.
static bool load_valid_snapshot(const char *path, spectrum_data_t *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t rd = fread(out, 1, sizeof(*out), f);
    fclose(f);
    if (rd != sizeof(*out) || !out->valid) return false;
    sanitize_loaded(out);      // F-07: те же гарантии, что для bk_*/spec_NNNN.bin (:1191)
    return true;
}

// P0 review fix: один буфер (heap, у вызывающего), не три копии по источникам.
// Лог для BACKUP уже дан restore_from_latest_backup_scanned. Вызывать под SPEC_LOCK.
static void restore_apply(restore_source_t src, spectrum_data_t *data)
{
    switch (src) {
    case RESTORE_SRC_MAIN:
        s_spectrum = *data;
        ESP_LOGI(TAG, "Restored autosave from current.bin: %" PRIu32 " counts, %" PRIu32 "s",
                 s_spectrum.total_counts, s_spectrum.total_time_sec);
        return;
    case RESTORE_SRC_TMP:
        s_spectrum = *data;
        ESP_LOGW(TAG, "Restored autosave from tmp (power loss mid-write): %" PRIu32 " counts, %" PRIu32 "s",
                 s_spectrum.total_counts, s_spectrum.total_time_sec);
        return;
    case RESTORE_SRC_BACKUP:
        s_spectrum = *data;
        return;
    default:
        memset(&s_spectrum, 0, sizeof(s_spectrum));
        return;
    }
}

// Хвост restore_resolve(): main/tmp уже проверены — если оба негодны, ровно
// ОДИН обход BACKUP_DIR (P3) и попытка прочитать самый новый годный снимок.
static restore_source_t restore_resolve_backup(spectrum_data_t *buf, bool main_valid, bool tmp_valid)
{
    backup_id_t have[BACKUP_KEEP_MAX * 2];
    int n = 0;
    if (!main_valid && !tmp_valid) {
        n = backup_scan(have, (int)(sizeof(have) / sizeof(have[0])));
        if (n > (int)(sizeof(have) / sizeof(have[0])))
            n = (int)(sizeof(have) / sizeof(have[0]));
    }
    restore_source_t src = restore_pick_source(main_valid, tmp_valid, n > 0);
    if (src == RESTORE_SRC_BACKUP && !restore_from_latest_backup_scanned(have, n, buf)) {
        ESP_LOGE(TAG, "Autosave restore: main+tmp invalid, backup listed but unreadable");
        src = RESTORE_SRC_NONE;
    }
    return src;
}

// Заполняет *buf данными выбранного источника (или не трогает его для NONE) и
// возвращает какой источник выбран; P3: один обход BACKUP_DIR (не два, как в
// f091b01: там max_session() и restore_from_latest_backup() сканировали дважды).
static restore_source_t restore_resolve(spectrum_data_t *buf)
{
    bool main_valid = load_valid_snapshot(AUTOSAVE_FILE, buf);
    bool tmp_valid = !main_valid && load_valid_snapshot(AUTOSAVE_TMP_FILE, buf);
    return restore_resolve_backup(buf, main_valid, tmp_valid);
}

void spectrum_restore_autosave(void)
{
    // P0 (независимое ревью f091b01): раньше 3×spectrum_data_t (~32.8 КБ
    // каждый, bins[8192]) лежали на стеке app_main разом — ~98 КБ против
    // CONFIG_ESP_MAIN_TASK_STACK_SIZE=3584. Теперь один буфер в куче,
    // источники проверяются последовательно, друг друга не переживая.
    // Метка — до malloc: её снятие (reset_mark_clear_if_current) смотрит на
    // s_mark_present, а main.c по ней шлёт прибору -rst (spectrum_reset_mark_undelivered).
    struct stat mark_st;
    unlink(RESET_MARK_TMP);          // F-03: сирота от обрыва питания до rename
    s_mark_present = (stat(RESET_MARK_FILE, &mark_st) == 0);
    s_mark_state = MARK_DELIVERED;   // пустая/нечитаемая метка — не стирать набор прибора
    if (s_mark_present) {
        FILE *mf = fopen(RESET_MARK_FILE, "rb");
        if (mf) {
            if (fgetc(mf) == MARK_PENDING) s_mark_state = MARK_PENDING;
            fclose(mf);
        }
    }
    spectrum_data_t *buf = malloc(sizeof(*buf));
    if (!buf) {
        ESP_LOGE(TAG, "Autosave restore: malloc(%u) failed, starting empty",
                 (unsigned)sizeof(*buf));
        SPEC_LOCK();
        memset(&s_spectrum, 0, sizeof(s_spectrum));
        SPEC_UNLOCK();
        return;
    }
    // Метка: Reset был, а спектр после него ещё не сохранён — всё на flash
    // (current.bin/.tmp, автоснимки bk_*) старше сброса. Метку не снимаем: её
    // снимет первый автосейв после сброса (повторная перезагрузка — тот же исход).
    // stat(), не access(): esp_littlefs не реализует access_p — access() там
    // всегда -1 (живой тест dev4 29.09: метка на flash была, restore её не увидел).
    restore_source_t src;
    if (s_mark_present) {
        ESP_LOGW(TAG, "Restore skipped: reset.mark present (Reset before reboot, nothing saved after it)");
        unlink(AUTOSAVE_TMP_FILE);
        unlink(AUTOSAVE_FILE);
        src = RESTORE_SRC_NONE;
    } else {
        src = restore_resolve(buf);
    }

    SPEC_LOCK();
    restore_apply(src, buf);
    SPEC_UNLOCK();
    free(buf);
}

// AWF-3: сохранить базу атомарно (tmp+rename, тот же atomic_write_snapshot,
// что автосейв и бэкапы). Вызывать ВНЕ SPEC_LOCK — сам снимает снимок под ним.
static uint32_t spectrum_base_snapshot(spectrum_data_t *buf)
{
    memset(buf, 0, sizeof(*buf));
    SPEC_LOCK();
    memcpy(buf->bins, s_base_bins, SPECTRUM_CHANNELS * sizeof(uint32_t));
    buf->total_time_sec = s_base_time_sec;
    buf->total_counts = s_base_total_counts;
    uint32_t gen = s_reset_gen;
    SPEC_UNLOCK();
    buf->valid = true;
    return gen;   // Н-3.4: поколение сброса на момент снимка
}

// F4 (итоговое ревью 25.09): молча пропускал запись базы, если занят
// http_io_gate — RAM (B1) и flash (B0) расходились до следующего fold.
// Теперь: флаг + ESP_LOGW + повтор на ближайшем тике main.c.
// N3 (ревью-2): main держит gate и пишет B1, CDC после НОВОГО fold видит gate
// занят и ставит pending=true (B2 не попал в этот заход) — затем main
// заканчивает и раньше слепо писал pending=!ok=false, СТИРАЯ true от CDC.
// Фикс: pending СНИМАЕТСЯ сразу при входе в критическую секцию (сразу после
// захвата gate, ДО самой записи на flash — окно гонки схлопывается с «вся
// запись» до одной строки под SPEC_LOCK), а НЕ после записи; завершение
// пишет флаг ТОЛЬКО при неудаче (SET, никогда unconditional CLEAR) — успешная
// запись никогда не стирает true, выставленный конкурентом. Рейт-лимит 10с
// на повтор (доп. защёлка поверх main.c 10с-тика).
static volatile bool s_base_save_pending = false;
static uint32_t s_base_save_last_attempt_ms = 0;
#define BASE_SAVE_RETRY_MIN_MS (10u * 1000u)

static void spectrum_base_save(void)
{
    if (!s_base_bins) return;
    spectrum_data_t *buf = malloc(sizeof(*buf));
    if (!buf) { ESP_LOGE(TAG, "base save: malloc failed"); return; }
    uint32_t snap_gen = spectrum_base_snapshot(buf);
    if (!http_io_gate_try_enter()) {
        SPEC_LOCK(); s_base_save_pending = true; SPEC_UNLOCK();
        ESP_LOGW(TAG, "base save: http_io_gate busy, deferred (retry on next tick)");
        free(buf);
        return;
    }
    // Claim ДО записи (не после) — сужает окно гонки с конкурентным fold+save.
    SPEC_LOCK(); s_base_save_pending = false; SPEC_UNLOCK();
    bool ok = atomic_write_snapshot(BASE_TMP_FILE, BASE_FILE, buf);
    if (!ok) {
        ESP_LOGE(TAG, "base save: write failed (errno=%d)", errno);
        SPEC_LOCK(); s_base_save_pending = true; SPEC_UNLOCK();
    }
    // Н-3.4 (release-gate 1.2.29): Сброс между снимком и rename — на flash легла
    // база ДО сброса (его unlink(base.bin) прошёл раньше rename). gen++ в Сбросе
    // идёт до его unlink, поэтому проверка после rename эту гонку закрывает.
    SPEC_LOCK(); bool stale = (snap_gen != s_reset_gen); SPEC_UNLOCK();
    if (ok && stale && unlink(BASE_FILE) == 0)
        ESP_LOGW(TAG, "base save: Reset during write — pre-reset base.bin removed");
    http_io_gate_leave();
    free(buf);
}

// Вызывать раз в main-тик (main.c) — no-op, если ничего не отложено, либо
// последняя попытка была < BASE_SAVE_RETRY_MIN_MS назад.
void spectrum_base_save_retry_tick(void)
{
    if (!s_base_save_pending) return;
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (now_ms - s_base_save_last_attempt_ms < BASE_SAVE_RETRY_MIN_MS) return;
    s_base_save_last_attempt_ms = now_ms;
    spectrum_base_save();
}

static void spectrum_base_apply_loaded(const spectrum_data_t *buf)
{
    SPEC_LOCK();
    // F6 (итоговое ревью 25.09): shown (D) уже восстановлен autosave'ом РАНЬШЕ
    // по порядку (main.c:69-70) — база обязана быть <= shown, иначе на первом
    // же коммите shown_counts-base_counts уйдёт в отрицательное (uint32 wrap
    // в spectrum_base_reset_detected_by_counts) и ложно свернёт МЕНЬШИЙ D
    // поверх настоящего. Такая база сама негодна (прибор сбросился, D
    // восстановлен меньшим через bk_*.bin, а на flash осталась база от
    // прошлой, более долгой сессии) — обнуляем её, не жертвуем D.
    if (buf->total_counts > s_spectrum.total_counts) {
        ESP_LOGW(TAG, "Restored base (%" PRIu32 ") > shown (%" PRIu32 ") -- "
                 "base invalid, zeroing", buf->total_counts, s_spectrum.total_counts);
        SPEC_UNLOCK();
        return;
    }
    memcpy(s_base_bins, buf->bins, SPECTRUM_CHANNELS * sizeof(uint32_t));
    s_base_time_sec = buf->total_time_sec;
    s_base_total_counts = buf->total_counts;
    SPEC_UNLOCK();
    ESP_LOGI(TAG, "Restored base: %" PRIu32 " counts, %" PRIu32 "s",
             s_base_total_counts, s_base_time_sec);
}

// AWF-3 (#3): база из base.bin. Файла нет (обновление с 1.2.23) — база
// нулевая; base.bin битый, а D валиден — тоже нулевая (не жертвуем D ради
// негодной базы, тот же принцип, что restore_pick_source в AWF-1).
void spectrum_restore_base(void)
{
    if (!s_base_bins) return;
    spectrum_data_t *buf = malloc(sizeof(*buf));
    if (!buf) { ESP_LOGE(TAG, "base restore: malloc failed"); return; }
    if (load_valid_snapshot(BASE_FILE, buf))
        spectrum_base_apply_loaded(buf);
    else
        ESP_LOGW(TAG, "base restore: base.bin missing/invalid — zero base");
    free(buf);
}

// #7: наблюдаемость для /api/status.
void spectrum_get_base_info(uint32_t *base_time, uint32_t *base_counts, uint32_t *dev_resets)
{
    SPEC_LOCK();
    if (base_time)   *base_time   = s_base_time_sec;
    if (base_counts) *base_counts = s_base_total_counts;
    if (dev_resets)  *dev_resets  = s_dev_resets;
    SPEC_UNLOCK();
}

int spectrum_delete_from_flash(int index)
{
    char path[64];
    snprintf(path, sizeof(path), "%s/spec_%04d.bin", SPEC_DIR, index);
    if (remove(path) != 0) return -1;
    ESP_LOGI(TAG, "Deleted %s", path);
    return 0;
}
// #FW-53: см. декларацию в atomspectra.h. Читается из HTTP-контекста, поэтому
// под тем же SPEC_LOCK, что и остальные публикуемые поля.
void spectrum_get_sweep_stats(uint32_t *commits, uint32_t *drops)
{
    SPEC_LOCK();
    if (commits) *commits = s_hist_commits;
    if (drops)   *drops   = s_hist_drops;
    SPEC_UNLOCK();
}

// #PERF-4 (P-014): снимок БЕЗ bins[8192]. spectrum_get_snapshot() копирует 32 КБ
// под SPEC_LOCK — тем же локом, который берёт spectrum_process_histogram_chunk()
// на каждый чанк от прибора. Потребителям, которым нужны только метаданные
// (серийник, калибровка, cps, температура), это стоило 8,5 % потерянных свипов
// на /api/device. Копируем хвост структуры после bins — ~200 Б вместо 32 КБ.
// offsetof, а не перечисление полей: новое поле структуры попадёт сюда само.
bool spectrum_get_meta(spectrum_data_t *out)
{
    const size_t off = offsetof(spectrum_data_t, total_counts);
    SPEC_LOCK();
    memcpy((uint8_t *)out + off, (const uint8_t *)&s_spectrum + off,
           sizeof(spectrum_data_t) - off);
    SPEC_UNLOCK();
    return out->valid;
}

// 1.2.36 H12: то же для /api/device без буфера sizeof(spectrum_data_t) (~33 КБ) на каждый запрос —
// только поля хвоста, нужные ответу (spectrum_calib_meta.h, ~110 Б на стеке httpd).
bool spectrum_get_calib_meta(spectrum_calib_meta_t *m)
{
    SPEC_LOCK();
    spectrum_calib_meta_from(&s_spectrum, m);
    SPEC_UNLOCK();
    return m->valid;
}
