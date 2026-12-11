#include "atomspectra.h"
#include "spectrogram.h"
#include "hist_drop_diag.h"
#include "flash_quiet.h"
#include "wf_seg_delete.h"      // #FW-65: collect-then-unlink (host-pure)
#include "wf_seg_pin.h"         // #REC-12 (sweep-A): пин чтения HTTP-слоем (host-pure)
#include "wf_seg_seq.h"         // P-042 (sweep-A): seg_seq = max(NVS, шапки flash) (host-pure)
#include "wf_seg_rebuild_range.h"  // М3: [g0,g1) для leftover после неудачной очистки (host-pure)
#include "calib_export.h"
#include "wf_ref_plan.h"        // #AUD-DUP1: опора первой строки после перезагрузки (host-pure)
#include "wf_tail_plan.h"       // #RST-TAIL: писать ли строку на этом тике (host-pure)
#include "wf_write_plan.h"      // ASWF v6 этап 1: решения писателя сегментов (host-pure)
#include "boot_config.h"         // #AUD-DUP1: boot_config_get_session() — опора годна одну загрузку       // R7 (sweep-A): единый признак «калибровка есть» в шапке
#include "wf_v6_plan.h"         // ASWF v6: формат строки/шапки/трейлера, NVS-blob (host-pure)
#include "esp_random.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_timer.h"   // #FW-21: монотонные часы для elapsed_sec (не зависят от NTP)
#include "nvs.h"   // #FW-15: настройки интервала/persist переживают ребут и clr_wf
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>       // #FW-65: ENOENT on unlink / opendir
#include <stdatomic.h>
#include <math.h>        // #FW-62: isnan для temp_at_open (t1 = NaN, пока -inf не прочитан)

static const char *TAG = "wf";

#define WF_SEG_DIR        STORAGE_PATH "/wf"          // каталог сегментов seg_NNNNN.aswf
#define WF_DATA           STORAGE_PATH "/wf_data.bin" // legacy (#REC-6) — только очистка
#define WF_META           STORAGE_PATH "/wf_meta.json"// legacy (#REC-6) — только очистка
#define WF_STATE          STORAGE_PATH "/wf_state.bin"
#define WF_FLASH_RESERVE  (1024 * 1024)
#define WF_SEG_PREP_ROW   (WF_SEG_MAX_ROWS / 2)  // #FW-8: фаза заблаговременного освобождения места кольцом
#define WF_STATE_MAGIC    0x53465731u   /* 'WFS1' — persist-состояние записи (#REC-6) */
// #FW-23: порог «время точно синхронизировано» — 2023-11-14. usb_host_cdc_init()
// (autostart водопада на первом USB-коннекте) стартует РАНЬШЕ init_sntp() в
// main.c, поэтому started_at при boot-автозапуске может зафиксироваться
// near-epoch-0 (1970), если ESP32 ещё не получил первый SNTP-ответ.
#define WF_SANE_EPOCH     1700000000

// #REC-11-A1/#FW-14: поля saved_rows/saved_at в шапке .aswf идут ПЕРВЫМИ,
// фикс. шириной WF_F_W (формат сохранён для совместимости читателей), но с
// #FW-14 всегда пишутся нулями и НЕ патчатся: 0 = «строк — из размера файла».
// JSON допускает пробелы перед значением → число выравнивается справа ("%*u").
#define WF_F_PRE        "{\"saved_rows\":"
#define WF_F_MID        ",\"saved_at\":"
#define WF_F_W          10

static uint16_t        *s_ring;
static uint32_t         s_capacity;
static uint32_t         s_head;
static uint32_t         s_count;
static uint16_t        *s_row;
static uint32_t        *s_prev;
static uint32_t         s_prev_total;
static uint16_t        *s_dur;       // #FW-5: кольцо реальных длительностей строк (сек), параллельно s_ring
static float           *s_temp;      // #FW-41: кольцо t1 детектора (°C), параллельно s_ring (NaN пока -inf не прочитан)
static uint32_t         s_prev_time; // #FW-5: предыдущее device total_time_sec (дельта = живое время среза)
static uint32_t         s_wf_resync_seen; // У-3: последний учтённый spectrum resync_seq
static spectrum_data_t *s_snap;     // start()/seg_header_build() (serial/calib для шапки)
// #FW-62: калибровка предыдущего сегмента — чтобы в шапке отметить факт её смены.
// Сравниваются сами коэффициенты, а не флаг «прибор что-то присылал»: -inf приходит
// раз в 30 минут и чаще всего несёт те же значения.
static double s_calib_prev[CALIB_COEFFS];
static bool   s_calib_prev_valid;
static bool   s_calib_changed;
static spectrum_data_t *s_wf_snap;  // приватный буфер периодического wf_task (P3-4)
static uint32_t        *s_baseline;     // PSRAM: 8192×uint32 — снимок накопительного спектра при start()
#define WF_REF_FILE STORAGE_PATH "/wf_ref.bin"      /* #AUD-DUP1 */
#define WF_REF_TMP  STORAGE_PATH "/wf_ref.bin.tmp"
static uint32_t       *s_ref_bins;      /* PSRAM: опора из wf_ref.bin до первого живого снимка */
static wf_ref_hdr_t    s_ref_hdr;
static wf_ref_choice_t s_ref_choice = WF_REF_FORCE_RESYNC;
static bool            s_ref_pending;   /* restore: первый живой снимок ещё не пришёл */
/* #AUD-RST: опора последней строки до Сброса — на случай, если прибор Сброс не выполнит */
static uint32_t       *s_pre_rst_bins;  /* PSRAM; NULL — правка выключена, прежнее поведение */
static uint32_t        s_pre_rst_total, s_pre_rst_time;
static bool            s_pre_rst_valid; /* опора сохранена, набор после Сброса ещё не опубликован */
static bool            s_prev_valid;    /* s_prev снят с опубликованного набора (valid) и без базы AWF-3 */
static volatile bool   s_wf_busy;       /* LK-16: wf_task внутри итерации (после проверки recording) */
/* F-3 (разбор 1c57e98): при базе AWF-3 ≠ 0 опора = база+прибор, набор после Сброса — только прибор;
 * строка против такой опоры недосчитала бы базу — правило #AUD-RST не применяем (прежний перенос). */
static bool wf_base_zero(void)
{
    uint32_t bt = 0, bc = 0;
    spectrum_get_base_info(&bt, &bc, NULL);
    return bt == 0 && bc == 0;
}
static float            s_dose_k;       // µSv/h per cps из NVS (0.0 → NaN в dose_rate строк)
static float           *s_dose_lut;     // PSRAM: 8192×float LUT кривой МД (NULL → scalar k)
static int              s_dose_curve_n; // точек загружено (0 → scalar k)
static volatile uint32_t s_dose_gen;   // #DOSE-A: поколение кривой/коэффициента; НЕЧЁТНОЕ — идёт (пере)загрузка LUT

static wf_status_t       s_status;
static wf_row_cb_t       s_row_cb;
// #FW-21: монотонная база старта ТЕКУЩЕЙ сессии записи (esp_timer, мкс от boot).
// Заводится в start() и restore() (обе точки total_rows=0). Из неё get_status
// считает elapsed_sec — честное «Время записи» без зависимости от NTP/wall-time.
// 0 = запись не идёт. Под s_lock (как и s_status).
static int64_t           s_started_uptime_us;
static SemaphoreHandle_t s_lock;     // защищает s_status / кольцо
static SemaphoreHandle_t s_fs_lock;  // защищает файловые операции с сегментами

// Состояние текущего открытого сегмента (под s_fs_lock).
static FILE     *s_seg_fp;
static uint32_t  s_seg_cur = 0xFFFFFFFFu;  // индекс открытого сегмента (0xFFFFFFFF = нет)
static uint32_t  s_seg_next;               // следующий индекс для нового сегмента
static uint32_t  s_seg_rows;               // строк записано в текущий открытый сегмент
static long      s_seg_opened_at;          // epoch открытия — шапка/лог, НЕ возрастной триггер
// #P-024 (issue #49): возраст сегмента от esp_timer, не от wall-clock — скачок
// SNTP / POST /api/time не должен мгновенно финализировать файл («age = 56 лет»).
static int64_t   s_seg_opened_uptime_us;
static bool      s_seg_rel_axis;           // latched at seg_open_new: header axis is relative
// #FW-8-FIX (2026-08-15): защёлка «make_room для текущего сегмента уже вызван».
// Раньше триггер жил только в строковом пути и стрелял по строгому s_seg_rows==PREP_ROW —
// при большом interval_sec сегмент закрывался по возрасту (WF_SEG_MAX_AGE_SEC) ЗАДОЛГО до
// 32-й строки, триггер не срабатывал никогда (см. P-006). Защёлка ОБЩАЯ для двух триггеров
// (строкового и добавленного ниже симметричного по времени в wf_fs_task): гарантия —
// make_room вызывается РОВНО ОДИН РАЗ за сегмент, каким бы из двух путей это ни случилось
// первым (взаимоисключающее ИЛИ). Сработавший первым путь исключает второй для ЭТОГО
// сегмента полностью — это не «у каждого пути своё exactly-once», а exactly-once на их
// объединении. Оба пути читают/пишут защёлку под одним и тем же FSLOCK (см. `seg_write_row`
// и `wf_fs_task`) — гонки между ними нет.
static bool      s_seg_prep_done;          // сброшена = ещё не вызывался make_room для этого сегмента
static uint32_t  s_seg_pinned = 0xFFFFFFFFu; // #REC-11-A2: сегмент в процессе выгрузки (claim) — кольцо его не трогает
static uint32_t  s_seg_zombie = 0xFFFFFFFFu; // AUD-ASW126 #2: delivered, unlink deferred
// #REC-12 (sweep-A): пин чтения HTTP-слоем + отметки «удаляется» (wf_seg_pin.h). Спинлок,
// а не s_fs_lock: httpd не должен вставать на секундных удержаниях писателя (#FW-61).
_Static_assert(WF_PIN_UNLINK_SLOTS == 4, "initializer below lists exactly 4 slots");
static wf_pull_pin_t s_pull_pin = {
    .pull = WF_PIN_NONE,
    .unlinking = { WF_PIN_NONE, WF_PIN_NONE, WF_PIN_NONE, WF_PIN_NONE },
};
static portMUX_TYPE  s_pin_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t  s_wf_epoch;                 // AUD-ASW126 #3: start/clear vs make_room window
static atomic_bool s_clear_pending = ATOMIC_VAR_INIT(false);

void spectrogram_clear_begin_pending(void)
{
    atomic_store(&s_clear_pending, true);
}

void spectrogram_clear_end_pending(void)
{
    atomic_store(&s_clear_pending, false);
}

bool spectrogram_clear_is_pending(void)
{
    return atomic_load(&s_clear_pending);
}
static uint32_t  s_seg_seq;                // #DATA-1b: глоб. монотонный номер сегмента (NVS-персист, переживает clear/ребут)
static uint32_t  s_seg_total_at_open;      // #DATA-1c: device cumulative total на момент открытия текущего сегмента
static char      s_hdr[WF_HDR_RESERVE];    // буфер сборки шапки (только под s_fs_lock)

// #FW-60: RAM-реестр сегментов — листинг без единого обращения к flash.
// Мотив: /api/waterfall/segments на каждый запрос делал opendir/readdir/stat + fopen и
// чтение шапки КАЖДОГО файла; замер на живой плате дал max 1550 мс против 77 мс у
// соседнего эндпоинта без flash — и это всего при четырёх сегментах.
// ИНВАРИАНТ: реестр меняется РОВНО там же, где s_status.seg_count (seg_finalize,
// make_room, seg_reconcile, spectrogram_clear, offload_done, seg_delete) + seg_open_new
// заводит запись для ещё не закрытого сегмента. Разошлись — значит пропущена точка.
// Ёмкость WF_SEG_REG_MAX и обоснование расчёта — в spectrogram.h (считается по
// МИНИМАЛЬНОМУ сегменту: закрытие по возрасту даёт файлы куда мельче мегабайтных).
// Тип wf_seg_reg_t и WF_SEG_REG_MAX объявлены в spectrogram.h — там же публичная
// функция снимка для HTTP-слоя.
#define WF_REG_CAP WF_SEG_REG_MAX
static wf_seg_reg_t s_seg_reg[WF_REG_CAP];

// Все reg_* вызываются УЖЕ ПОД LOCK() и сами лок не берут — иначе рекурсивный захват
// в точках, где статус правится вместе с реестром одной транзакцией.
static int reg_find(uint32_t idx)
{
    for (int i = 0; i < WF_REG_CAP; i++)
        if (s_seg_reg[i].valid && s_seg_reg[i].idx == idx) return i;
    return -1;
}

static int reg_free_slot(void)
{
    for (int i = 0; i < WF_REG_CAP; i++)
        if (!s_seg_reg[i].valid) return i;
    return -1;
}

// Повторное открытие того же idx перезаписывает запись, а не плодит дубль.
static void reg_add(uint32_t idx, uint32_t seg_seq, int64_t started_at)
{
    int i = reg_find(idx);
    if (i < 0) i = reg_free_slot();
    if (i < 0) {
        // Молчать нельзя: листинг недосчитается сегмента, а файл на flash есть.
        ESP_LOGW(TAG, "seg registry full (%d), seg_%05" PRIu32 " not tracked", WF_REG_CAP, idx);
        return;
    }
    s_seg_reg[i].idx        = idx;
    s_seg_reg[i].seg_seq    = seg_seq;
    s_seg_reg[i].started_at = started_at;
    s_seg_reg[i].rows       = 0;
    // #FW-61: заготовка = шапка + baseline, без строк. Дальше растёт в reg_update_open.
    s_seg_reg[i].bytes      = (uint32_t)WF_SEG_HEADER + (uint32_t)WF_BASELINE_BYTES;
    s_seg_reg[i].g0         = 0;      // #FW-19: диапазон строк сессии неизвестен (g0==g1),
    s_seg_reg[i].g1         = 0;      // seg_open_new выставит его для сегмента этой сессии
    s_seg_reg[i].finalized  = false;
    s_seg_reg[i].clean      = 0;
    s_seg_reg[i].fin_err    = 0;
    s_seg_reg[i].valid      = true;
}
// #FW-19 (sweep-A): начало диапазона строк сессии у только что открытого сегмента.
static void reg_set_range(uint32_t idx, uint32_t g0)
{
    int i = reg_find(idx);
    if (i >= 0) { s_seg_reg[i].g0 = g0; s_seg_reg[i].g1 = g0; }
}

// #FW-19: новая сессия (start) — нумерация строк начинается с 0, диапазоны прежней
// сессии теряют смысл: такие сегменты экспорт выдаёт как «старые» (по idx, целиком).
static void reg_clear_ranges(void)
{
    for (int i = 0; i < WF_REG_CAP; i++) { s_seg_reg[i].g0 = 0; s_seg_reg[i].g1 = 0; }
}

// Отсутствие записи здесь — рассинхрон (финализируем то, чего реестр не видел).
// #FW-61: bytes — ФАКТИЧЕСКИЙ размер (stat), не формула (см. поле в spectrogram.h).
// bytes==0 = «неизвестен», тогда прежнее значение сохраняем: устаревшее лучше ложного нуля.
static void reg_mark_finalized(uint32_t idx, uint32_t rows, uint32_t bytes)
{
    int i = reg_find(idx);
    if (i < 0) {
        ESP_LOGW(TAG, "seg registry: finalize of untracked seg_%05" PRIu32, idx);
        return;
    }
    s_seg_reg[i].rows      = rows;
    if (bytes) s_seg_reg[i].bytes = bytes;
    s_seg_reg[i].finalized = true;
}

// #FW-61: живой счётчик строк открытого сегмента. Раньше листинг до самой финализации
// отдавал rows=0, хотя строки уже писались, — внешняя трассировка ролловера видела
// константу вместо роста. Зовётся под уже взятым LOCK (там же, где flash_rows++),
// поэтому дополнительного захвата не добавляет.
// #FW-19 (sweep-A): g_end — глобальный индекс строки, СЛЕДУЮЩЕЙ за последней записанной
// в этот сегмент (конец полуинтервала [g0,g1) строк сессии).
static void reg_update_open(uint32_t idx, uint32_t rows, uint32_t bytes, uint32_t g_end)
{
    int i = reg_find(idx);
    if (i < 0) return;
    s_seg_reg[i].rows  = rows;
    s_seg_reg[i].bytes = bytes;
    s_seg_reg[i].g1    = g_end;
}

// Удаление отсутствующего — не ошибка: точки удаления работают и с файлами,
// которых реестр не знал (огрызки, найденные реконсиляцией).
static void reg_remove(uint32_t idx)
{
    int i = reg_find(idx);
    if (i >= 0) s_seg_reg[i].valid = false;
}

static void reg_clear_all(void)
{
    for (int i = 0; i < WF_REG_CAP; i++) s_seg_reg[i].valid = false;
}

// Определение spectrogram_seg_registry_snapshot() — ниже по файлу, после макросов LOCK().

// #FW-6: расцепление acquisition↔flash. wf_task (producer) только набирает строки
// в кольцо и будит wf_fs_task (consumer), который пишет сегменты в своём темпе —
// латентность стирания флеша (1МБ unlink на границе ~31с) больше НЕ тормозит такт.
static SemaphoreHandle_t s_fs_sig;     // будит consumer на новую строку
static QueueHandle_t     s_del_q;      // #HTTP-FS1: pull-ack удаления для wf_fs_task
#define WF_DEL_Q_LEN 8
// epoch = s_wf_epoch на момент ack: start/clear его меняют (clear обнуляет нумерацию),
// и ack прежней сессии не должен удалить новый сегмент с тем же индексом.
typedef struct { uint32_t idx; uint32_t epoch; } wf_del_req_t;
// #FW-13 фикс №2: коммит свипа спектра (конец USB-burst) будит producer — снапшот
// и flash-запись строки уходят в тихое окно, а не в случайную фазу 1-с тика.
static SemaphoreHandle_t s_commit_sig;
// #RST-TAIL: внеочередная строка перед Сбросом. Обработчик Сброса ставит s_tail_force и будит wf_task;
// wf_task закрывает строку вне очереди (wf_tail_should_row) и в начале следующего оборота отдаёт s_tail_done.
static volatile bool s_tail_force;
static volatile bool s_tail_inflight;
static SemaphoreHandle_t s_tail_done;
static SemaphoreHandle_t s_tail_mtx;
// #FW-8 F2: отдельный listener для wf_fs_task — ждать quiet между слайсами baseline/fsync.
static SemaphoreHandle_t s_fs_quiet_sig;
static TaskHandle_t      s_wf_fs_task;
static uint32_t          s_fs_flushed; // глоб. индекс следующей строки к записи на флеш
static uint8_t          *s_fs_buf;     // PSRAM-буфер строки для consumer (16384 Б)
static uint8_t          *s_row_pack;   // PSRAM pack WF_ROW_STRIDE (16410) — one writer
static uint16_t          s_fs_dur;     // длительность копируемой строки (только в consumer)
static float             s_fs_temp;    // #FW-41: t1 копируемой строки (только в consumer)

static bool wait_flash_quiet_can_take(void)
{
    return s_fs_quiet_sig && s_wf_fs_task &&
           xTaskGetCurrentTaskHandle() == s_wf_fs_task;
}

/** Block until post-commit quiet budget has slice headroom (or give up). */
static void wait_flash_quiet(void)
{
    const int64_t need = flash_quiet_slice_guard_us();
    if (flash_quiet_can_write(need)) return;
    if (!wait_flash_quiet_can_take()) {
        for (int i = 0; i < 40 && !flash_quiet_can_write(need); i++)
            vTaskDelay(pdMS_TO_TICKS(50));
        return;
    }
    /* Do NOT Take(0)-clear: a Give may have arrived during prior flash work. */
    for (int i = 0; i < 4; i++) {
        if (flash_quiet_can_write(need)) return;
        (void)xSemaphoreTake(s_fs_quiet_sig, pdMS_TO_TICKS(1500));
        if (flash_quiet_can_write(need)) return;
    }
}

/** fwrite in quiet-budget slices; returns false on I/O error or hard stall.
 *  Steady-state respects can_start_slice; after 4 idle rounds forces one slice
 *  (same as seg_open_new baseline) so USB-offline / silent-commit cannot hang. */
static bool fwrite_quiet_slices(FILE *f, const uint8_t *src, size_t len)
{
    size_t off = 0;
    int idle_rounds = 0;
    size_t max_rounds = (len / FLASH_QUIET_SLICE_BYTES) + 8;
    size_t rounds = 0;
    while (off < len) {
        if (++rounds > max_rounds) return false;
        wait_flash_quiet();
        if (!flash_quiet_writer_lock(flash_quiet_writer_lock_ticks())) return false;
        size_t before = off;
        bool force = (idle_rounds >= 4);
        /* Multiple slices in one quiet window while guard remains (or one forced). */
        while (off < len && (force || flash_quiet_can_start_slice())) {
            size_t n = len - off;
            if (n > FLASH_QUIET_SLICE_BYTES) n = FLASH_QUIET_SLICE_BYTES;
            size_t wr = fwrite(src + off, 1, n, f);
            if (wr != n) {
                flash_quiet_writer_unlock();
                return false;
            }
            off += wr;
            force = false; /* at most one forced slice per outer round */
            if (!flash_quiet_can_start_slice()) break;
        }
        flash_quiet_writer_unlock();
        if (off == before)
            idle_rounds++;
        else
            idle_rounds = 0;
    }
    return true;
}

/** After closing a ~1 MiB segment, wait out 2 quiet windows before fopen. */
static void wait_after_seg_close(void)
{
    for (int i = 0; i < 2; i++) {
        if (wait_flash_quiet_can_take())
            (void)xSemaphoreTake(s_fs_quiet_sig, pdMS_TO_TICKS(1500));
        wait_flash_quiet();
    }
}

#define LOCK()     do { if (s_lock)    xSemaphoreTake(s_lock,    portMAX_DELAY); } while (0)
#define UNLOCK()   do { if (s_lock)    xSemaphoreGive(s_lock);    } while (0)
// ВАЖНО про порядок захвата: разрешено брать LOCK ВНУТРИ FSLOCK (FS→status),
// и НИКОГДА наоборот. spectrogram_get_status берёт только LOCK — взаимоблокировки нет.
#define FSLOCK()   do { if (s_fs_lock) xSemaphoreTake(s_fs_lock, portMAX_DELAY); } while (0)
#define FSUNLOCK() do { if (s_fs_lock) xSemaphoreGive(s_fs_lock); } while (0)

// #FW-60: единственная reg_*-функция, берущая лок сама — её зовёт HTTP-слой снаружи.
// Копия по возрастанию idx: порядок нужен, чтобы листинг не прыгал между запросами.
// Сортировка вставкой: массив до WF_SEG_REG_MAX (256) записей, худший случай ~32 тыс.
// перестановок по 32 Б — доли миллисекунды на 240 МГц, лок держится только на время копии.
// #FW-19 (sweep-A): тело вынесено без захвата лока — экспорт снимает реестр вместе со
// статусом и длительностями кольца под ОДНИМ LOCK (spectrogram_export_snapshot).
static int reg_snapshot_locked(wf_seg_reg_t *out, int cap)
{
    int n = 0;
    for (int i = 0; i < WF_REG_CAP && n < cap; i++) {
        if (!s_seg_reg[i].valid) continue;
        int j = n++;
        while (j > 0 && out[j - 1].idx > s_seg_reg[i].idx) { out[j] = out[j - 1]; j--; }
        out[j] = s_seg_reg[i];
    }
    return n;
}

int spectrogram_seg_registry_snapshot(wf_seg_reg_t *out, int cap)
{
    LOCK();
    int n = reg_snapshot_locked(out, cap);
    UNLOCK();
    return n;
}

// #REC-12 (sweep-A): обёртки wf_seg_pin.h под спинлоком s_pin_mux (критсекция — только
// сравнение нескольких uint32, без I/O и без других локов).
#define PIN_LOCKED(expr) do { taskENTER_CRITICAL(&s_pin_mux); expr; taskEXIT_CRITICAL(&s_pin_mux); } while (0)
static bool pin_read_held(uint32_t idx)    { bool r; PIN_LOCKED(r = wf_pin_pull_held(&s_pull_pin, idx)); return r; }
static bool pin_unlink_begin(uint32_t idx) { bool r; PIN_LOCKED(r = wf_pin_unlink_begin(&s_pull_pin, idx)); return r; }
static void pin_unlink_end(uint32_t idx)   { PIN_LOCKED(wf_pin_unlink_end(&s_pull_pin, idx)); }
bool spectrogram_seg_pin_read(uint32_t idx)
{
    bool r;
    PIN_LOCKED(r = wf_pin_pull_try(&s_pull_pin, idx));
    if (!r) ESP_LOGW(TAG, "pin_read seg_%05" PRIu32 " refused (unlinking or slot busy)", idx);
    return r;
}
void spectrogram_seg_unpin_read(uint32_t idx) { PIN_LOCKED(wf_pin_pull_release(&s_pull_pin, idx)); }

static void wf_task(void *arg);
static void wf_fs_task(void *arg);                            // #FW-6 consumer

// #REC-6: переживает ребут/сбой питания. Пишется на start/stop/clear; читается
// на boot в spectrogram_restore(). Решает, возобновлять ли запись.
typedef struct {
    uint32_t magic;
    uint32_t interval_sec;
    int64_t  started_at;     // time_t — непрерывная шкала времени N42
    uint8_t  active;         // запись была активна на момент сохранения
    uint8_t  persist;        // писалось во Flash
    uint8_t  _pad[6];
} wf_state_t;

static void write_state(bool active)
{
    wf_state_t st = {
        .magic        = WF_STATE_MAGIC,
        .interval_sec = s_status.interval_sec,
        .started_at   = (int64_t)s_status.started_at,
        .active       = active ? 1 : 0,
        .persist      = s_status.persist ? 1 : 0,
    };
    FILE *f = fopen(WF_STATE, "wb");
    if (!f) { ESP_LOGW(TAG, "cannot write state file"); return; }
    fwrite(&st, 1, sizeof(st), f);
    fclose(f);
}

// #FW-15: interval/persist — пользовательские НАСТРОЙКИ, а не state записи.
// WF_STATE стирается clr_wf=1 (FW-3) на буте, и автостарт (FW-2) поднимал бы
// compile-time дефолт (5 с). NVS переживает clear/ребут — настройки живут здесь.
#define WF_SETTINGS_NS "wf"
#include "wf_v6_fw.inc"   // ASWF v6: состояние писателя, NVS-blob, трейлер, мета строк кольца

static void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open(WF_SETTINGS_NS, NVS_READONLY, &h) != ESP_OK) return;  // нет записи — дефолты
    uint32_t iv = 0; uint8_t ps = 0;
    if (nvs_get_u32(h, "interval", &iv) == ESP_OK &&
        iv >= WF_INTERVAL_MIN && iv <= WF_INTERVAL_MAX)
        s_status.interval_sec = iv;
    if (nvs_get_u8(h, "persist", &ps) == ESP_OK)
        s_status.persist = (ps != 0);
    uint32_t dose_bits = 0;
    if (nvs_get_u32(h, "dose_k_bits", &dose_bits) == ESP_OK)
        memcpy(&s_dose_k, &dose_bits, 4);
    uint32_t seq = 0;                       // #DATA-1b: глоб. номер сегмента переживает clear/ребут
    if (nvs_get_u32(h, "seg_seq", &seq) == ESP_OK)
        s_seg_seq = seq;
    uint32_t evicted = 0;                   // #FW-56: накопительные вытеснения кольцом
    if (nvs_get_u32(h, "seg_evict", &evicted) == ESP_OK)
        s_status.seg_evicted = evicted;
    uint32_t lost = 0;                      // #FW-57: накопительные реальные потери
    if (nvs_get_u32(h, "seg_lost", &lost) == ESP_OK)
        s_status.seg_lost = lost;
    v6_blob_load(h);   // ASWF v6
    nvs_close(h);
}
#define DOSE_CURVE_PATH       "/storage/dose_curve.csv"
#define DOSE_CURVE_MAX_POINTS 512

static void build_dose_lut(const float *ch_arr, const float *k_arr, int n)
{
    if (!s_dose_lut || n <= 0) return;
    int pi = 0;
    for (int ci = 0; ci < WF_CHANNELS; ci++) {
        float ch = (float)ci;
        if (n == 1) { s_dose_lut[ci] = k_arr[0]; continue; }
        if (ch <= ch_arr[0])   { s_dose_lut[ci] = k_arr[0];   continue; }
        if (ch >= ch_arr[n-1]) { s_dose_lut[ci] = k_arr[n-1]; continue; }
        while (pi + 1 < n - 1 && ch_arr[pi + 1] <= ch) pi++;
        float t = (ch - ch_arr[pi]) / (ch_arr[pi+1] - ch_arr[pi]);
        s_dose_lut[ci] = k_arr[pi] + t * (k_arr[pi+1] - k_arr[pi]);
    }
}

static void dose_curve_load_impl(void)
{
    if (!s_dose_lut) { s_dose_curve_n = 0; return; }
    static float ch_buf[DOSE_CURVE_MAX_POINTS];
    static float k_buf[DOSE_CURVE_MAX_POINTS];
    int n = 0;
    FILE *f = fopen(DOSE_CURVE_PATH, "r");
    if (!f) { s_dose_curve_n = 0; ESP_LOGI(TAG, "dose_curve: no file"); return; }
    char line[80];
    while (fgets(line, sizeof(line), f) && n < DOSE_CURVE_MAX_POINTS) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
        if (*p != '.' && (*p < '0' || *p > '9')) continue; // заголовок
        float ch, k;
        if (sscanf(p, "%f,%f", &ch, &k) == 2 && ch >= 0.0f && ch < WF_CHANNELS && k >= 0.0f)
            ch_buf[n] = ch, k_buf[n] = k, n++;
    }
    fclose(f);
    if (n < 1) { s_dose_curve_n = 0; ESP_LOGW(TAG, "dose_curve: 0 valid points"); return; }
    // insertion sort по channel
    for (int i = 1; i < n; i++) {
        float tc = ch_buf[i], tk = k_buf[i]; int j = i - 1;
        while (j >= 0 && ch_buf[j] > tc) { ch_buf[j+1] = ch_buf[j]; k_buf[j+1] = k_buf[j]; j--; }
        ch_buf[j+1] = tc; k_buf[j+1] = tk;
    }
    build_dose_lut(ch_buf, k_buf, n);
    s_dose_curve_n = n;
    ESP_LOGI(TAG, "dose_curve: %d points loaded", n);
}

// #DOSE-A: публичная загрузка кривой = обёртка над прежним телом (dose_curve_load_impl). Поколение нечётное на время
// пересборки LUT на месте и чётное после: monitor_task отбрасывает сэмплы, посчитанные по полупересобранной LUT.
void spectrogram_load_dose_curve(void)
{
    s_dose_gen++;
    dose_curve_load_impl();
    s_dose_gen++;
}

// 0 = нет МД (ни кривой, ни k), 1 = scalar (k, µSv/h на 1 cps), 2 = curve (LUT по каналам). Кривая приоритетнее k.
int spectrogram_dose_mode(void)
{
    if (s_dose_lut && s_dose_curve_n > 0) return 2;
    if (s_dose_k > 0.0f && s_dose_k < 1.0e30f) return 1;
    return 0;
}

uint32_t spectrogram_dose_gen(void) { return s_dose_gen; }

// Σ (cur[i]-prev[i]) * lut[i] по каналам, µSv/h·с (float, нулевые Δ пропускаются). false: режим не curve, LUT нет,
// либо где-то cur[i] < prev[i] (откат гистограммы = сброс) — вызывающий не смешивает такой сэмпл с остальными.
bool spectrogram_dose_delta_sum(const uint32_t *prev, const uint32_t *cur, float *out_wsum)
{
    if (!s_dose_lut || s_dose_curve_n <= 0 || !prev || !cur || !out_wsum) return false;
    float w = 0.0f;
    for (int i = 0; i < WF_CHANNELS; i++) {
        uint32_t c = cur[i], p = prev[i];
        if (c == p) continue;
        if (c < p) return false;
        w += (float)(c - p) * s_dose_lut[i];
    }
    *out_wsum = w;
    return true;
}
int spectrogram_get_dose_curve_n(void) { return s_dose_curve_n; }

float spectrogram_compute_dose_rate(const uint16_t *bins, uint32_t dur)
{
    uint32_t nan_bits = 0x7FC00000u;
    float result;
    memcpy(&result, &nan_bits, 4);
    if (dur == 0) return result;
    if (s_dose_lut && s_dose_curve_n > 0) {
        double wsum = 0.0;
        for (int i = 0; i < WF_CHANNELS; i++) wsum += (double)bins[i] * s_dose_lut[i];
        result = (float)(wsum / (double)dur);
    } else if (s_dose_k > 0.0f) {
        uint64_t total = 0;
        for (int i = 0; i < WF_CHANNELS; i++) total += bins[i];
        result = ((float)total / (float)dur) * s_dose_k;
    }
    return result;
}

static void settings_save(uint32_t interval_sec, bool persist)
{
    nvs_handle_t h;
    if (nvs_open(WF_SETTINGS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "cannot save wf settings");
        return;
    }
    nvs_set_u32(h, "interval", interval_sec);
    nvs_set_u8(h, "persist", persist ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

static uint32_t flash_free_bytes(void)
{
    size_t total = 0, used = 0;
    if (esp_littlefs_info("storage", &total, &used) != ESP_OK) return 0;
    return (uint32_t)(total - used);
}

// ----------------------------------------------------------------------------
//  Сегменты .aswf
// ----------------------------------------------------------------------------

static void seg_path(char *out, size_t cap, uint32_t idx)
{
    snprintf(out, cap, WF_SEG_DIR "/seg_%05" PRIu32 ".aswf", idx);
}

static bool seg_name_index(const char *name, uint32_t *idx)
{
    return wf_seg_name_index(name, idx);
}

// Собрать JSON-шапку сегмента v5 в s_hdr (добита пробелами до WF_HDR_RESERVE).
// saved_rows/saved_at — первыми, фикс. ширины (#FW-14: всегда 0). started_at —
// время открытия ЭТОГО сегмента. row_fields — полное самоописание строки v5
// (#FW-41: +temperature float32 перед crc32).
static bool seg_header_build(long started_at)
{
    aswf6_hdr_t h = {0};
    h.is_segment = true;
    h.seg_seq = s_seg_seq;
    h.total_at_open = s_seg_total_at_open;
    h.interval_sec = s_status.interval_sec;
    h.started_at = started_at;
    // #FW-62: температура детектора на момент открытия сегмента и признак того, что
    // калибровка отличается от предыдущего сегмента. Температура в СТРОКАХ уже есть
    // (#FW-41), но опорное значение в шапке избавляет от вычитывания строк ради одного
    // числа; признак смены калибровки отвечает на вопрос «однороден ли сегмент», ради
    // которого и затевался разбор сдвига.
    // Источник тот же, что у поля temperature в строках (#FW-41): device_info_t.t1 из -inf.
    // valid=false (ещё не пришёл -inf) — поле просто не пишем, вместо ложного «0 °C».
    const device_info_t *di_ = spectrum_get_device_info();
    if (di_ && di_->valid && !isnan(di_->t1)) { h.has_temp = true; h.temp_at_open = (double)di_->t1; }
    h.calib_changed = s_calib_changed;
    if (s_snap && s_snap->serial_number[0]) h.serial = s_snap->serial_number;
    if (calib_export_present(s_snap)) { h.calibration = s_snap->calibration; h.calib_n = s_snap->calib_order + 1; }
    /* link to the previous committed segment: its number is the one before the current */
    wf6_hdr_from_state(&h, &s_blob, s_seg_seq - 1u, &s_v6, s_open_row_seq);
    h.baseline_crc32 = v6_baseline_crc();
    return aswf6_hdr_build(s_hdr, &h, &s_seg_hdr_crc);
}
// Записать префикс "ASWF"+u32(reserve) и s_hdr с начала файла.
static bool seg_write_full_header(FILE *f)
{
    uint8_t pre[8];
    uint32_t reserve = WF_HDR_RESERVE;
    pre[0] = 'A'; pre[1] = 'S'; pre[2] = 'W'; pre[3] = 'F';
    pre[4] = (uint8_t)(reserve);       pre[5] = (uint8_t)(reserve >> 8);
    pre[6] = (uint8_t)(reserve >> 16); pre[7] = (uint8_t)(reserve >> 24);
    if (fseek(f, 0, SEEK_SET) != 0) return false;
    if (fwrite(pre, 1, 8, f) != 8) return false;
    if (fwrite(s_hdr, 1, WF_HDR_RESERVE, f) != (size_t)WF_HDR_RESERVE) return false;
    return true;
}

// #FW-14: функции патча шапки (seg_read_rows/seg_patch_rows/seg_patch_counts)
// удалены — saved_rows/saved_at всегда 0 («выводить из размера файла»), патч
// offset 14/34 был LittleFS COW-заморозкой всего хвоста файла (#FW-8).

// #REC-12 (sweep-A): удалить свой огрызок (пустой/недосозданный сегмент), если его не
// читает HTTP-слой. Читают — оставляем: boot-реконсиляция снесёт его как пустой.
static void seg_unlink_unpinned(uint32_t idx, const char *p)
{
    if (!pin_unlink_begin(idx)) {
        ESP_LOGW(TAG, "unlink %s deferred: segment is being read", p);
        return;
    }
    unlink(p);
    pin_unlink_end(idx);
}

static uint32_t s_seg_interval;                 // interval_sec of the open segment
static bool     s_seg_has_cal;                  // calibration of the open segment
static double   s_seg_cal[CALIB_COEFFS];
static uint32_t s_seg_row_err;                  // WF_FIN_ROW_* bits collected while writing rows
static uint32_t s_last_fin_err;                 // result of the last finalization
static int64_t  s_seg_last_fsync_us;            // monotonic (esp_timer) time of the last fsync

// Закрыть текущий открытый сегмент. rows>0 → валидный .aswf, seg_count++.
// rows==0 → удалить пустой огрызок. (под s_fs_lock)
static bool seg_finalize(void)
{
    if (!s_seg_fp) return true;
    wait_flash_quiet();
    hist_drop_diag_wf_flash_begin("finalize");
    if (!flash_quiet_writer_lock(pdMS_TO_TICKS(500))) {
        hist_drop_diag_wf_flash_end();
        return false;
    }
    bool ok = true;
    if (s_seg_rows > 0) {
        // #FW-8/#FW-14: шапку НЕ патчить НИКОГДА. LittleFS хранит файл
        // обратно-связанным CTZ-списком: запись в offset 14/34 = copy-on-write
        // всего хвоста (1 МБ ≈ 25-45 c заморозки flash-кэша, трасса
        // fw8_rollover_trace.py 2026-07-02; даже 10-строчный огрызок ≈ 4-7 c).
        // Конвенция: saved_rows=0 в шапке = «строк — из размера файла».
        // Все потребители и так выводят rows из payload/stride: вьюер
        // (waterfall_viewer.html:162), /api/waterfall/segments, boot-reconcile.
        // Финализация = fflush+fsync+fclose. fsync here is once per ≤64 rows /
        // age rollover (not the class-B per-row metronome). Unconditional so a
        // live-USB power loss does not leave size=0 → reconcile unlink.
        // ASWF v6: трейлер в конце файла (шапка не патчится)
        bool trailer_ok = v6_trailer_write(s_seg_fp);
        int rc_flush = fflush(s_seg_fp);
        int rc_sync  = fsync(fileno(s_seg_fp));
        int rc_close = fclose(s_seg_fp);
        s_seg_fp = NULL;
        flash_quiet_writer_unlock();
        // #FW-61: фактический размер файла — stat уже после fclose, данные на flash.
        char fp_[80]; seg_path(fp_, sizeof(fp_), s_seg_cur);
        struct stat fsb;
        bool stat_ok = (stat(fp_, &fsb) == 0);
        uint32_t fbytes = stat_ok ? (uint32_t)fsb.st_size : 0;
        uint32_t expected = s_seg_rows * (uint32_t)WF_ROW_STRIDE
                          + (uint32_t)WF_SEG_HEADER
                          + (uint32_t)WF_BASELINE_BYTES
                          + (uint32_t)ASWF6_TRAILER;
        uint32_t err = wf_fin_err_bits(s_seg_row_err, rc_flush, rc_sync, rc_close,
                                       stat_ok, fbytes, expected);
        if (!trailer_ok) err |= WF_FIN_FFLUSH;
        s_last_fin_err = err;
        uint32_t rows_actual = s_seg_rows;
        if (stat_ok) {
            uint32_t r = wf_rows_from_size(fbytes,
                                           (uint32_t)WF_SEG_HEADER + (uint32_t)WF_BASELINE_BYTES,
                                           (uint32_t)WF_ROW_STRIDE);
            if (r < s_seg_rows) rows_actual = r;
        }
        if (!wf_fin_ok(err)) {
            ESP_LOGE(TAG, "seg_%05" PRIu32 " finalize err=0x%" PRIx32
                     " actual=%" PRIu32 " expected=%" PRIu32,
                     s_seg_cur, err, fbytes, expected);
        } else {
            ESP_LOGI(TAG, "seg_%05" PRIu32 ".aswf finalized (%" PRIu32 " rows)",
                     s_seg_cur, rows_actual);
        }
        LOCK();
        s_status.seg_count++;
        reg_mark_finalized(s_seg_cur, rows_actual, fbytes);
        int ri = reg_find(s_seg_cur);
        if (ri >= 0) { s_seg_reg[ri].clean = wf_fin_ok(err) ? WF6_CLEAN_TRUE : WF6_CLEAN_FALSE; s_seg_reg[ri].fin_err = (uint8_t)err; }
        UNLOCK();
        v6_seg_finalized(err);
        ok = wf_fin_ok(err);
    } else {
        fclose(s_seg_fp);
        s_seg_fp = NULL;
        flash_quiet_writer_unlock();
        char p[64]; seg_path(p, sizeof(p), s_seg_cur);
        ESP_LOGW(TAG, "seg_%05" PRIu32 ".aswf DROP: finalize with 0 rows", s_seg_cur);
        seg_unlink_unpinned(s_seg_cur, p);
        LOCK(); reg_remove(s_seg_cur); UNLOCK();   // #FW-60: файла нет — записи тоже
        s_last_fin_err = 0;
    }
    s_seg_cur  = 0xFFFFFFFFu;
    s_seg_rows = 0;
    s_seg_prep_done = false;
    s_seg_row_err = 0;
    hist_drop_diag_wf_flash_end();
    return ok;
}

typedef struct { FILE *f; const char *path; long hdr_started_at; } seg_open_ctx_t;

static bool seg_op_header(void *ctx)
{
    seg_open_ctx_t *c = (seg_open_ctx_t *)ctx;
    // #DATA-1b/1c: снимок метаданных сегмента ДО сборки шапки (оба идут в JSON).
    // seg_seq — глоб. монотонный, переживает clear/ребут (NVS); total_at_open —
    // накопительный total прибора сейчас (reconciliation на PC).
    s_seg_total_at_open = spectrum_get_current()->total_counts;
    // #FW-14: saved_rows=0 / saved_at=0 = «выводить из размера файла» — шапка
    // никогда не патчится (патч offset 14/34 = LittleFS COW всего хвоста с
    // заморозкой flash-кэша, #FW-8). Время строк несут поля dur (v2) +
    // started_at; saved_at потребители шапки не используют.
    // #FW-62: освежить метаданные ПЕРЕД сборкой шапки. Раньше s_snap снимался только
    // при старте записи и при восстановлении после ребута, поэтому ВСЕ сегменты длинной
    // сессии несли калибровку, снятую в первую секунду. Прибор за это время прогревается,
    // термокомпенсация двигает усиление и присылает новую калибровку очередным -inf —
    // прошивка её принимает, а в шапки она не попадала: файл описывал сам себя неверно,
    // и это ровно тот «сегмент со сдвинутой калибровкой», что видел оператор.
    // spectrum_get_meta, а не get_snapshot: копирует ~200 Б хвоста структуры вместо
    // 32 КБ bins под тем же локом, который берёт приём гистограммы (#PERF-4). bins в
    // s_snap при этом сохраняются — они нужны для baseline и заполняются в start/restore.
    spectrum_get_meta(s_snap);
    // #FW-62: сравниваем с калибровкой предыдущего сегмента. Первый сегмент сессии
    // сменой не считается — сравнивать не с чем.
    s_calib_changed = false;
    // R7 (sweep-A): тот же признак, что у поля calibration в шапке — нулевая калибровка
    // не пишется в шапку, значит и «предыдущей калибровкой» для calib_changed не считается.
    if (calib_export_present(s_snap)) {
        if (s_calib_prev_valid &&
            memcmp(s_calib_prev, s_snap->calibration, sizeof(s_calib_prev)) != 0) {
            s_calib_changed = true;
            ESP_LOGW(TAG, "seg_%05" PRIu32 ": calibration changed since previous segment",
                     s_seg_next);
        }
        memcpy(s_calib_prev, s_snap->calibration, sizeof(s_calib_prev));
        s_calib_prev_valid = true;
    }
    wait_flash_quiet();
    if (!seg_header_build(c->hdr_started_at)) { ESP_LOGE(TAG, "header does not fit %s", c->path); return false; }
    if (!flash_quiet_writer_lock(pdMS_TO_TICKS(500))) {
        ESP_LOGE(TAG, "header lock failed %s", c->path);
        return false;
    }
    bool ok = seg_write_full_header(c->f);
    flash_quiet_writer_unlock();
    if (!ok) {
        ESP_LOGE(TAG, "header write failed %s", c->path);
        return false;
    }
    // Запоминаем параметры открытого сегмента.
    LOCK(); s_seg_interval = s_status.interval_sec; UNLOCK();
    s_seg_has_cal = calib_export_present(s_snap);
    memcpy(s_seg_cal, s_snap->calibration, sizeof(s_seg_cal));
    return true;
}
static bool seg_op_baseline(void *ctx)
{
    seg_open_ctx_t *c = (seg_open_ctx_t *)ctx;
    // v3: baseline секция (WF_CHANNELS×uint32 LE) между header и payload
    // #FW-8 F2: пишем слайсами в quiet-окнах — 32 КБ одним куском = class B drops.
    const uint8_t *src = s_baseline ? (const uint8_t *)s_baseline : NULL;
    static const uint8_t zeroes[FLASH_QUIET_SLICE_BYTES] = {0};
    size_t left = (size_t)WF_BASELINE_BYTES;
    size_t off = 0;
    while (left > 0) {
        wait_flash_quiet();
        if (!flash_quiet_writer_lock(flash_quiet_writer_lock_ticks())) {
            ESP_LOGE(TAG, "baseline lock failed %s", c->path);
            return false;
        }
        size_t n = left > FLASH_QUIET_SLICE_BYTES ? FLASH_QUIET_SLICE_BYTES : left;
        const uint8_t *chunk = src ? (src + off) : zeroes;
        if (!src && n > sizeof(zeroes)) n = sizeof(zeroes);
        if (fwrite(chunk, 1, n, c->f) != n) {
            flash_quiet_writer_unlock();
            ESP_LOGE(TAG, "baseline write failed %s", c->path);
            return false;
        }
        flash_quiet_writer_unlock();
        off += n;
        left -= n;
    }
    return true;
}

static bool seg_op_flush(void *ctx)
{
    seg_open_ctx_t *c = (seg_open_ctx_t *)ctx;
    wait_flash_quiet();
    if (!flash_quiet_writer_lock(flash_quiet_writer_lock_ticks())) {
        return false;
    }
    bool ok = fflush(c->f) == 0;
    flash_quiet_writer_unlock();
    /* Skip fsync on open — open is frequent with live USB; finalize always
     * fsyncs. Row batch fsync remains offline-only. */
    return ok;
}

static void seg_op_commit(void *ctx, uint32_t seq)
{
    (void)ctx;
    // ASWF v6: u32 "seg_seq" (для отката на v5) и blob "wf_seg" одним nvs_commit
    // (v6_seg_opened itself waits for a quiet flash window.)
    v6_seg_opened(seq);
}
static void seg_op_abort(void *ctx)
{
    seg_open_ctx_t *c = (seg_open_ctx_t *)ctx;
    ESP_LOGE(TAG, "seg open failed: %s", c->path);
    fclose(c->f);
    seg_unlink_unpinned(s_seg_next, c->path);
}

// Открыть новый сегмент (rows=0). mkdir + 1 повтор при отсутствии каталога.
// (под s_fs_lock)
static bool seg_open_new(void)
{
    int64_t t0 = esp_timer_get_time();
    /* #FW-8 F2: не стартовать fopen/NVS/header mid-burst — только в quiet. */
    wait_flash_quiet();
    hist_drop_diag_wf_flash_begin("open");
    char p[64];
    seg_path(p, sizeof(p), s_seg_next);
    // #FW-14: "wb" — шапка после открытия не читается и не патчится
    // (конвенция saved_rows=0, см. seg_finalize).
    FILE *f = fopen(p, "wb");
    if (!f) {
        mkdir(WF_SEG_DIR, 0777);
        f = fopen(p, "wb");
        if (!f) {
            ESP_LOGE(TAG, "cannot open %s", p);
            hist_drop_diag_wf_flash_end();
            return false;
        }
    }
    long now = (long)time(NULL);
    // #P-024: ASWF_FORMAT.md — started_at=0, пока часы < WF_SANE_EPOCH (ось относительная).
    // Ненулевой near-epoch хуже нуля: потребитель читает любое >0 как абсолютный UTC.
    long hdr_started_at = (now < (long)WF_SANE_EPOCH) ? 0L : now;
    s_seg_rel_axis = (hdr_started_at == 0);

    seg_open_ctx_t c = { .f = f, .path = p, .hdr_started_at = hdr_started_at };
    wf_open_ops_t ops = {
        .write_header   = seg_op_header,
        .write_baseline = seg_op_baseline,
        .flush          = seg_op_flush,
        .commit         = seg_op_commit,
        .abort_open     = seg_op_abort,
    };

    if (!wf_seg_open_run(&ops, &c, &s_seg_seq)) {
        // wf_seg_open_run вызвал abort_open (fclose + unlink) и вернул s_seg_seq.
        hist_drop_diag_wf_flash_end();
        return false;
    }

    s_seg_fp        = f;
    s_seg_cur       = s_seg_next;
    s_seg_rows      = 0;
    s_seg_opened_at = now;
    s_seg_opened_uptime_us = esp_timer_get_time();
    s_seg_last_fsync_us = esp_timer_get_time();
    s_seg_prep_done = false;
    s_seg_row_err = 0;
    s_seg_next++;
    // #FW-60: запись заводится СРАЗУ при открытии — те же seg_seq/started_at, что ушли
    // в шапку файла (см. сборку шапки выше), поэтому листингу нечего дочитывать с flash.
    // #FW-19 (sweep-A): seg_open_new зовётся из seg_write_row для строки g = s_fs_flushed
    // (consumer инкрементирует его после записи) — с неё и начинается диапазон сегмента.
    LOCK();
    reg_add(s_seg_cur, s_seg_seq, (int64_t)hdr_started_at);
    reg_set_range(s_seg_cur, s_fs_flushed);
    UNLOCK();
    ESP_LOGI(TAG, "seg_%05" PRIu32 ".aswf opened in %lld us", s_seg_cur,
             (long long)(esp_timer_get_time() - t0));
    hist_drop_diag_wf_flash_end();
    return true;
}
// Минимальный индекс среди ЗАВЕРШЁННЫХ сегментов (≠ текущего открытого).
// 0xFFFFFFFF — нечего удалять. (под s_fs_lock)
static uint32_t seg_oldest_completed(bool skip_zombie)
{
    DIR *d = opendir(WF_SEG_DIR);
    if (!d) return 0xFFFFFFFFu;
    uint32_t best = 0xFFFFFFFFu;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        uint32_t idx;
        if (!seg_name_index(e->d_name, &idx)) continue;
        if (s_seg_fp && idx == s_seg_cur) continue;  // открытый — пропустить
        if (idx == s_seg_pinned) continue;           // #REC-11-A2: выгружается прямо сейчас — не удалять
        if (pin_read_held(idx)) continue;            // #REC-12 (sweep-A): читается HTTP-слоем — не удалять
        if (skip_zombie && idx == s_seg_zombie) continue;
        if (idx < best) best = idx;
    }
    closedir(d);
    return best;
}

/** Unlink a completed segment only in a post-commit quiet window.
 *  ~1 MiB LittleFS unlink freezes SPI the same way as a fat fwrite (class B).
 *  Returns true only if the file was actually removed. */
static bool quiet_unlink_path(const char *p)
{
    wait_flash_quiet();
    wait_after_seg_close();
    if (!flash_quiet_writer_lock(pdMS_TO_TICKS(2000))) {
        ESP_LOGW(TAG, "unlink deferred (no writer lock): %s", p);
        return false;
    }
    hist_drop_diag_wf_flash_begin("unlink");
    bool ok = (unlink(p) == 0);
    if (ok) ESP_LOGW(TAG, "unlinked: %s", p);
    else    ESP_LOGW(TAG, "unlink failed: %s", p);
    hist_drop_diag_wf_flash_end();
    flash_quiet_writer_unlock();
    return ok;
}

// Кольцо keep-last: пока на Flash меньше need байт — удалять старейший
// ЗАВЕРШЁННЫЙ сегмент. Текущий открытый не трогаем. (под s_fs_lock)
static void make_room(uint32_t need)
{
    while (flash_free_bytes() < need) {
        uint32_t oldest = seg_oldest_completed(false); /* ring may delete zombie */
        if (oldest == 0xFFFFFFFFu) break;        // только открытый/пусто — выйти
        char p[64];
        seg_path(p, sizeof(p), oldest);
        // #REC-12 (sweep-A): отметка «удаляется» ДО отпускания FSLOCK — читатель не
        // запинит этот файл в окне unlink; запинен уже (между выбором и отметкой) — выходим,
        // как при неудачном unlink: следующий вызов выберет другой (пиненные пропускаются).
        if (!pin_unlink_begin(oldest)) break;
        /* Release FS lock across quiet wait + unlink (can take seconds). */
        FSUNLOCK();
        bool removed = quiet_unlink_path(p);
        FSLOCK();
        pin_unlink_end(oldest);
        if (!removed) break;                     // same oldest would spin forever
        if (oldest == s_seg_zombie) {
            s_seg_zombie = 0xFFFFFFFFu;
            s_seg_evicted_delivered++;           // ASWF v6: вытеснен уже доставленный push-выгрузкой
        }
        LOCK();
        // #FW-57: seg_lost НЕ трогаем здесь — это безопасное вытеснение (данные уже
        // скачаны/устарели), не потеря. Раньше оба события шли в одно поле seg_dropped.
        s_status.seg_evicted++;
        uint32_t evicted_now = s_status.seg_evicted;
        if (s_status.seg_count) s_status.seg_count--;
        reg_remove(oldest);                      // #FW-60: вытеснен кольцом — из реестра тоже
        s_status.flash_full = true;              // индикатор: кольцо хоть раз сработало
        UNLOCK();
        // #FW-56: персист СРАЗУ, а не при открытии следующего сегмента. Первая
        // версия откладывала запись — и провалила проверку: вытеснение идёт по
        // prep-триггеру в СЕРЕДИНЕ сегмента, до открытия следующего проходит до
        // 32 строк, и ребут в этом окне уносил счётчик (наблюдалось 1 -> 0).
        // Цена приемлема: рядом только что отработал unlink ~1 МБ (секунды),
        // NVS-транзакция на его фоне незаметна и происходит не чаще вытеснений.
        {
            nvs_handle_t nh;
            if (nvs_open(WF_SETTINGS_NS, NVS_READWRITE, &nh) == ESP_OK) {
                nvs_set_u32(nh, "seg_evict", evicted_now);
                nvs_commit(nh);
                nvs_close(nh);
            }
        }
        ESP_LOGW(TAG, "ring: evicted seg_%05" PRIu32 ".aswf (evicted total=%" PRIu32 ")",
                 oldest, evicted_now);
    }
}

/* #FW-65: BSS, not httpd stack — 256×24 = 6 KiB (same size that overflowed
 * h_segments when it was a local). Only touched under FSLOCK. */
static char s_clear_names[WF_SEG_REG_MAX][24];
static void *fw_opendir(void *ctx, const char *path)
{
    (void)ctx;
    return opendir(path);
}

static const char *fw_readdir(void *ctx, void *dir)
{
    (void)ctx;
    struct dirent *e = readdir((DIR *)dir);
    return e ? e->d_name : NULL;
}

static int fw_closedir(void *ctx, void *dir)
{
    (void)ctx;
    return closedir((DIR *)dir);
}

static int fw_unlink(void *ctx, const char *path)
{
    (void)ctx;
    if (quiet_unlink_path(path)) return 0;
    return (errno == ENOENT) ? 1 : -1;
}

static wf_dir_ops_t fw_dir_ops(void)
{
    wf_dir_ops_t o = {
        .ctx = NULL,
        .opendir = fw_opendir,
        .readdir = fw_readdir,
        .closedir = fw_closedir,
        .unlink = fw_unlink,
    };
    return o;
}

static int seg_count_on_disk(void)
{
    wf_dir_ops_t ops = fw_dir_ops();
    DIR *probe = opendir(WF_SEG_DIR);
    if (!probe) return (errno == ENOENT) ? 0 : -1;
    closedir(probe);
    return wf_seg_count_on_disk(&ops, WF_SEG_DIR);
}

static int seg_delete_all(void)
{
    wf_dir_ops_t ops = fw_dir_ops();
    return wf_seg_delete_all(&ops, WF_SEG_DIR,
                             (char *)s_clear_names, sizeof(s_clear_names[0]),
                             WF_SEG_REG_MAX, WF_SEG_CLEAR_PASSES);
}

// Определить stride и payload-offset существующего сегмента по JSON-шапке.
// v3: stride=16402, payload_offset=4104+32768; v2: stride=16386, offset=4104;
// v1 (нет row_stride): stride=16384, offset=4104. Позиция файла → 0 после вызова.
static uint32_t seg_detect_stride(FILE *f)
{
    char hdr[320];
    if (fseek(f, 8, SEEK_SET) != 0) { fseek(f, 0, SEEK_SET); return WF_ROW_BYTES; }
    size_t rd = fread(hdr, 1, sizeof(hdr) - 1, f);
    fseek(f, 0, SEEK_SET);
    hdr[rd] = '\0';
    return wf6_parse_stride(hdr, WF_ROW_BYTES);   // legacy v1 без row_stride -> WF_ROW_BYTES
}
static int seg_detect_version(FILE *f)
{
    char hdr[320];
    if (fseek(f, 8, SEEK_SET) != 0) { fseek(f, 0, SEEK_SET); return 2; }
    size_t rd = fread(hdr, 1, sizeof(hdr) - 1, f);
    fseek(f, 0, SEEK_SET);
    hdr[rd] = '\0';
    const char *p = strstr(hdr, "\"version\":");
    if (p) {
        int v = (int)strtol(p + 10, NULL, 10);   // 10 = strlen("\"version\":")
        if (v >= 1 && v <= 9) return v;
    }
    return 2;   // default
}

static long seg_payload_offset(FILE *f)
{
    return seg_detect_version(f) >= 3
        ? (long)(8 + WF_HDR_RESERVE + WF_BASELINE_BYTES)
        : (long)(8 + WF_HDR_RESERVE);
}

// #FW-57: NVS-персист seg_lost сразу при обнаружении (как seg_evicted в make_room) —
// откладывать до следующего события нельзя, иначе ребут в узком окне унесёт счётчик.
static void persist_seg_lost_if_any(uint32_t lost, uint32_t lost_total)
{
    if (!lost) return;
    nvs_handle_t nh;
    if (nvs_open(WF_SETTINGS_NS, NVS_READWRITE, &nh) == ESP_OK) {
        nvs_set_u32(nh, "seg_lost", lost_total);
        nvs_commit(nh);
        nvs_close(nh);
    }
    ESP_LOGW(TAG, "seg reconcile: %" PRIu32 " segment(s) LOST this boot (total lost=%" PRIu32 ")",
             lost, lost_total);
}

// #FW-60: вытащить seg_seq/started_at из шапки УЖЕ ОТКРЫТОГО файла — единственное место,
// где реестр читает flash (один раз за буте, а не на каждый HTTP-запрос). Не нашли поле —
// оставляем 0: листинг отдаст null, как и раньше при нечитаемой шапке.
static void seg_read_ids_open(FILE *f, uint32_t *seq, int64_t *started)
{
    // Читаем шапку ЦЕЛИКОМ в уже существующий статический буфер s_hdr: поля лежат
    // не в начале JSON (замер на реальном файле: "seg_seq" на смещении 830,
    // "started_at" на 886 — после длинного списка описаний полей формата), поэтому
    // первая редакция с 512-байтовым окном не находила их и молча отдавала null.
    // s_hdr свободен: он нужен только для СБОРКИ шапки при открытии сегмента, а
    // реконсиляция работает под тем же s_fs_lock и сегментов не открывает.
    *seq = 0; *started = 0;
    // #FW-61: проверка сигнатуры и факта разбора числа — восстановлены. Они были в
    // удалённой wf_seg_read_ids и исчезли молча: при усечённой шапке ключ может попасть
    // в прочитанное, а цифры — нет, и strtoul вернул бы 0 как достоверное значение.
    char sig[4];
    if (fseek(f, 0, SEEK_SET) != 0) return;
    if (fread(sig, 1, 4, f) != 4 || memcmp(sig, "ASWF", 4) != 0) return;
    if (fseek(f, 8, SEEK_SET) != 0) return;          // 8 = "ASWF" + uint32 reserve
    size_t n = fread(s_hdr, 1, WF_HDR_RESERVE - 1, f);
    if (n < 32) return;
    s_hdr[n] = '\0';
    char *end;
    char *p = strstr(s_hdr, "\"seg_seq\":");
    if (p) { unsigned long v = strtoul(p + 10, &end, 10); if (end != p + 10) *seq = (uint32_t)v; }
    p = strstr(s_hdr, "\"started_at\":");
    if (p) { long long v = strtoll(p + 13, &end, 10); if (end != p + 13) *started = (int64_t)v; }
}

// #FW-61: размер ТЕКУЩЕГО (пишущегося) сегмента по числу строк. Здесь формула законна:
// открытый сегмент всегда создан ЭТОЙ прошивкой, значит геометрия v5. Для завершённых и
// восстановленных с flash файлов размер берётся stat'ом — там версия может быть любой.
static inline uint32_t seg_bytes_for_rows(uint32_t rows)
{
    return rows * (uint32_t)WF_ROW_STRIDE + (uint32_t)WF_SEG_HEADER + (uint32_t)WF_BASELINE_BYTES;
}

// #FW-61: закрыть в реестре сегмент, брошенный аварийно (сбой записи строки). Файл
// остался на flash с уцелевшими строками, поэтому помечаем его завершённым с фактическим
// размером — иначе приёмник, берущий только finalized, обойдёт его стороной, и кольцо
// сотрёт годные данные. Размер берём stat'ом: при обрыве fwrite в файле может лежать
// частично записанная строка, и формула по числу строк дала бы заниженное значение.
static void seg_reg_close_dropped(uint32_t idx, uint32_t rows)
{
    if (idx == 0xFFFFFFFFu) return;
    char p[80];
    seg_path(p, sizeof(p), idx);
    struct stat sb;
    uint32_t bytes = (stat(p, &sb) == 0) ? (uint32_t)sb.st_size : 0;
    LOCK();
    reg_mark_finalized(idx, rows, bytes);
    int ri = reg_find(idx);
    if (ri >= 0) { s_seg_reg[ri].clean = WF6_CLEAN_FALSE; s_seg_reg[ri].fin_err = WF_FIN_ROW_WRITE | WF_FIN_NOT_FINALIZED; }
    s_status.seg_count++;   // файл остаётся завершённым — счётчик обязан это отражать
    UNLOCK();
}
// boot-реконсиляция: пройти каталог, для каждого сегмента rows = из размера файла.
// rows==0 → удалить огрызок. Шапки НЕ патчатся (#FW-14: saved_rows=0 = derive-from-
// size, патч = COW-заморозка #FW-8). Восстановить s_seg_next/seg_count. (под s_fs_lock)
static void seg_reconcile(void)
{
    mkdir(WF_SEG_DIR, 0777);                      // гарантировать каталог
    DIR *d = opendir(WF_SEG_DIR);
    uint32_t maxidx = 0, completed = 0, lost = 0;
    uint32_t flash_max_seq = 0;                   // P-042: максимум seg_seq по шапкам
    bool any = false;
    if (d) {
        struct dirent *e;
        char p[80];
        while ((e = readdir(d)) != NULL) {
            uint32_t idx;
            if (!seg_name_index(e->d_name, &idx)) continue;
            snprintf(p, sizeof(p), WF_SEG_DIR "/%.32s", e->d_name);  // имя ≤24 (seg_name_index), %.32s = доказуемая граница для -Wformat-truncation
            struct stat sb;
            if (stat(p, &sb) != 0) continue;
            FILE *f = fopen(p, "rb");
            if (!f) continue;
            uint32_t stride = seg_detect_stride(f);   // v3=16402, v2=16386, v1=16384
            long poff = seg_payload_offset(f);         // v3=36872, v1/v2=4104
            long payload = (long)sb.st_size - poff;
            uint32_t rows = payload > 0 ? (uint32_t)(payload / stride) : 0;
            // ASWF v6: clean = на конце файла действующий трейлер (v<=5 -> null)
            uint8_t last64[ASWF6_TRAILER];
            bool got64 = payload >= ASWF6_TRAILER && fseek(f, -(long)ASWF6_TRAILER, SEEK_END) == 0 &&
                         fread(last64, 1, sizeof(last64), f) == sizeof(last64);
            uint8_t clean = wf6_clean(stride, payload, got64 ? last64 : NULL);
            // P-042 (sweep-A): шапку читаем ДО решения об удалении огрызка — его seg_seq
            // тоже уже выдан (огрызок мог быть последним открытым), иначе номер повторится.
            uint32_t rseq; int64_t rstart;
            seg_read_ids_open(f, &rseq, &rstart);
            flash_max_seq = wf_seg_seq_fold_max(flash_max_seq, rseq);
            if (rows == 0) {
                // #FW-54 (I2): молчаливое удаление здесь стоило потери открытого
                // сегмента при ребуте (P-016). Причина и арифметика — в журнал.
                // #FW-57: и в счётчик seg_lost (см. хвост функции) — консервативно,
                // reconcile не отличает «был пуст с начала» от «строки на flash,
                // fsync не успел» (P-016 root cause).
                ESP_LOGW(TAG, "reconcile DROP %s: size=%ld poff=%ld stride=%" PRIu32 " -> rows=0",
                         e->d_name, (long)sb.st_size, poff, stride);
                fclose(f); unlink(p); lost++; continue;
            }
            // #FW-60: наполнить реестр, пока файл открыт. Все найденные реконсиляцией
            // сегменты завершены по определению (открытый после ребута не продолжается,
            // #REC-6 пишет в НОВЫЙ файл), поэтому finalized=true. rseq/rstart прочитаны выше.
            fclose(f);
            LOCK();
            reg_add(idx, rseq, rstart);
            // #FW-61: размер берём из уже сделанного stat — он ТОЧЕН для любой версии
            // формата, включая pre-v5 файлы, пережившие обновление прошивки.
            reg_mark_finalized(idx, rows, (uint32_t)sb.st_size);
            int ri = reg_find(idx);
            if (ri >= 0) {
                s_seg_reg[ri].clean = clean;
                s_seg_reg[ri].fin_err = clean == WF6_CLEAN_FALSE ? WF_FIN_NOT_FINALIZED : 0;
            }
            UNLOCK();
            completed++;
            if (!any || idx > maxidx) { maxidx = idx; any = true; }
        }
        closedir(d);
    }
    s_seg_next = any ? maxidx + 1 : 0;
    s_seg_cur  = 0xFFFFFFFFu;
    s_seg_fp   = NULL;
    s_seg_rows = 0;
    s_seg_prep_done = false;
    // P-042 (sweep-A): после стирания NVS (factory.bin по 0x0) s_seg_seq == 0 — продолжаем
    // с максимума по шапкам живых сегментов, а не с 1 поверх них (wf_seg_seq.h).
    {
        uint32_t resumed = wf_seg_seq_resume(s_seg_seq, flash_max_seq);
        if (resumed != s_seg_seq)
            ESP_LOGW(TAG, "seg_seq restored from flash headers: NVS=%" PRIu32 " -> %" PRIu32,
                     s_seg_seq, resumed);
        s_seg_seq = resumed;
    }
    // #FW-57: seg_lost — накопительный (как seg_evicted), НЕ обнуляется ребутом:
    // молчаливое обнуление счётчика ПОТЕРЬ ребутом — тот же класс дефекта
    // наблюдаемости, что породил ложный P-015 для seg_evicted, здесь цена выше.
    LOCK();
    // #FW-60: реестр наполнен выше по ходу обхода; здесь только сверка инварианта
    // «реестр == seg_count». Расхождение означает пропущенную точку обновления.
    s_status.seg_count = completed;
    s_status.seg_lost  += lost;
    uint32_t lost_total = s_status.seg_lost;
    UNLOCK();
    persist_seg_lost_if_any(lost, lost_total);
    ESP_LOGI(TAG, "seg reconcile: %" PRIu32 " segments, next=%" PRIu32, completed, s_seg_next);
}

// ----------------------------------------------------------------------------

static void ring_push(const uint16_t *row, uint16_t dur, float temp, const wf_row_meta_t *meta)
{
    memcpy(s_ring + (size_t)s_head * WF_CHANNELS, row, WF_ROW_BYTES);
    s_dur[s_head]  = dur;                // #FW-5: реальная длительность среза (сек)
    s_temp[s_head] = temp;               // #FW-41: t1 детектора на момент закрытия строки (°C, NaN если нет -inf)
    s_meta[s_head] = *meta;   // ASWF v6
    s_head = (s_head + 1) % s_capacity;
    if (s_count < s_capacity) s_count++;
}
void spectrogram_init(void)
{
    s_lock    = xSemaphoreCreateMutex();
    s_fs_lock = xSemaphoreCreateMutex();
    memset(&s_status, 0, sizeof(s_status));
    s_status.interval_sec = WF_INTERVAL_DEFAULT;
    s_status.persist      = true;
    settings_load();   // #FW-15: поверх дефолтов — сохранённые настройки из NVS
    s_seg_cur             = 0xFFFFFFFFu;

    s_capacity = WF_RING_ROWS_DEFAULT;
    size_t ring_bytes = (size_t)s_capacity * WF_ROW_BYTES;
    s_ring = heap_caps_malloc(ring_bytes, MALLOC_CAP_SPIRAM);
    while (!s_ring && s_capacity > 16) {
        s_capacity /= 2;
        ring_bytes = (size_t)s_capacity * WF_ROW_BYTES;
        s_ring = heap_caps_malloc(ring_bytes, MALLOC_CAP_SPIRAM);
    }
    // #FW-5: параллельное кольцо длительностей (s_capacity уже финализирована выше).
    s_dur  = heap_caps_malloc((size_t)s_capacity * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    // #FW-41: параллельное кольцо температур t1 (float, °C). ~1 КБ на 256 строк.
    s_temp = heap_caps_malloc((size_t)s_capacity * sizeof(float), MALLOC_CAP_SPIRAM);
    // ASWF v6: время закрытия, флаги и насыщение строки (+12 Б на строку, 3 КБ на 256)
    s_meta = heap_caps_calloc((size_t)s_capacity, sizeof(wf_row_meta_t), MALLOC_CAP_SPIRAM);
    s_prev = heap_caps_malloc(WF_CHANNELS * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    /* #AUD-RST + #AUD-DUP1: один буфер 32 КБ на две роли. Опора из wf_ref.bin нужна только в restore()
     * и на первом живом снимке; опора до Сброса захватывается не раньше той же итерации, после
     * переноса s_ref_bins → s_prev. Гейт 1.2.29 (Codeaudit TH-07): min_free_heap у порога 512 КБ. */
    if (!s_ref_bins) s_ref_bins = heap_caps_malloc(WF_CHANNELS * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    s_pre_rst_bins = s_ref_bins;
    if (!s_pre_rst_bins) ESP_LOGW(TAG, "pre-reset reference alloc failed -- #AUD-RST disabled");   /* F-8 */
    s_row  = heap_caps_malloc(WF_ROW_BYTES, MALLOC_CAP_SPIRAM);
    s_snap     = heap_caps_malloc(sizeof(spectrum_data_t), MALLOC_CAP_SPIRAM);
    s_wf_snap  = heap_caps_malloc(sizeof(spectrum_data_t), MALLOC_CAP_SPIRAM);
    s_fs_buf   = heap_caps_malloc(WF_ROW_BYTES, MALLOC_CAP_SPIRAM);   // #FW-6 consumer
    s_row_pack = heap_caps_malloc(WF_ROW_STRIDE, MALLOC_CAP_SPIRAM);  // AUD-ASW126 #5
    // v3: baseline (32 КБ) — не критично, пишем нули если нет PSRAM
    s_baseline = heap_caps_calloc(WF_CHANNELS, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!s_baseline) ESP_LOGW(TAG, "baseline alloc failed — zeros on start");
    // v3: LUT кривой мощности дозы (32 КБ PSRAM, nullable)
    s_dose_lut = heap_caps_malloc(WF_CHANNELS * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!s_dose_lut) ESP_LOGW(TAG, "dose_lut alloc failed — curve disabled");

    if (!s_ring || !s_dur || !s_temp || !s_prev || !s_row || !s_snap || !s_wf_snap || !s_fs_buf || !s_row_pack || !s_meta) {
        ESP_LOGE(TAG, "PSRAM alloc failed");
        s_status.ready = false;
        return;
    }
    s_status.ready         = true;
    s_status.ring_capacity = s_capacity;
    ESP_LOGI(TAG, "waterfall ready: ring=%" PRIu32 " rows (%u KB PSRAM)",
             s_capacity, (unsigned)(ring_bytes / 1024));

    // #FW-6: семафор-будильник consumer'а создаём ДО запуска producer'а.
    s_fs_sig = xSemaphoreCreateBinary();
    if (!s_fs_sig) { ESP_LOGE(TAG, "fs sig create failed"); s_status.ready = false; return; }
    s_del_q = xQueueCreate(WF_DEL_Q_LEN, sizeof(wf_del_req_t));   // NULL → delete_async отвечает 503
    if (!s_del_q) ESP_LOGE(TAG, "seg delete queue create failed");
    // #FW-13 фикс №2: подписка producer'а на коммиты свипов (NULL — останется 1-с тик).
    s_commit_sig = xSemaphoreCreateBinary();
    if (s_commit_sig) spectrum_add_commit_listener(s_commit_sig);
    s_fs_quiet_sig = xSemaphoreCreateBinary();
    if (s_fs_quiet_sig) spectrum_add_commit_listener(s_fs_quiet_sig);
    s_tail_done = xSemaphoreCreateBinary();   // #RST-TAIL
    s_tail_mtx  = xSemaphoreCreateMutex();
    // wf_fs_task (consumer, prio 2 < producer): весь flash-I/O (opendir/readdir +
    // snprintf шапки на стеке → 8192). Producer prio 3 всегда вытесняет — такт точнее.
    xTaskCreatePinnedToCore(wf_fs_task, "wf_fs", 8192, NULL, 2, &s_wf_fs_task, 1);
    // stack 8192: producer теперь без FS, но оставляем запас (snapshot + row_cb).
    xTaskCreatePinnedToCore(wf_task, "wf", 8192, NULL, 3, NULL, 1);
    spectrogram_load_dose_curve(); // попытка; FS смонтирована в main до вызова init()
}

// #FW-6: запись одной строки в сегмент. Вызывается ТОЛЬКО из wf_fs_task без
// удержанных локов — берёт s_fs_lock сам. Логика идентична прежнему inline-блоку
// wf_task: финализация по лимиту строк/возраста, кольцо keep-last, ленивое
// открытие сегмента, запись 16384 Б спектра + 2 Б длительности (uint16 LE) + fsync.
// Consumes the row in every case EXCEPT when no segment could be opened
// (returns false; caller must NOT advance s_fs_flushed and will retry later).
static wf_open_backoff_t s_open_backoff;    // pause between failed segment opens: 1,2,4,8,16,30 s
static uint32_t          s_seg_open_fail;   // number of failed segment opens
static bool seg_write_row(const uint8_t *row, uint16_t dur, float temp, const wf_row_meta_t *meta, uint32_t g, uint32_t row_epoch)
{
    FSLOCK();
    if (!wf_row_is_current(row_epoch, s_wf_epoch)) { FSUNLOCK(); return true; }   // row of a previous recording session
    /* ASWF v6: inside one segment row_seq grows strictly by 1; a gap closes the file */
    if (s_seg_fp && (wf6_must_close(&s_v6, s_seg_rows, g) || s_seg_rec_session != s_v6.rec_session)) {
        if (!seg_finalize()) { FSUNLOCK(); return false; }   // файл не закрыт: строку не писать, повтор позже
        wait_after_seg_close();
    }
    // #FW-14: здесь только ролловер по строкам; возрастной (10 мин,
    // WF_SEG_MAX_AGE_SEC) живёт в цикле wf_fs_task — при interval > возраста
    // проверка в write-пути ждала бы следующей строки часами, файл висел открытым.
    // Огрызок теперь дёшев (без патча шапки, saved_rows=0 = derive-from-size),
    // растягивать возраст до 64*interval (#FW-8) больше незачем.
    if (s_seg_fp) {
        spectrum_get_meta(s_snap);
        LOCK(); uint32_t iv = s_status.interval_sec; UNLOCK();
        if (wf_seg_params_changed(s_seg_interval, iv, s_seg_has_cal, s_seg_cal,
                                  calib_export_present(s_snap), s_snap->calibration, CALIB_COEFFS)) {
            ESP_LOGW(TAG, "interval/calibration changed: closing segment");
            s_seg_close_flags |= 1u;
            if (!seg_finalize()) { FSUNLOCK(); return false; }   // файл не закрыт: строку не писать, повтор позже
            wait_after_seg_close();
        }
    }
    if (s_seg_fp && s_seg_rows >= WF_SEG_MAX_ROWS) {
        if (!seg_finalize()) { FSUNLOCK(); return false; }   // файл не закрыт: строку не писать, повтор позже
        /* fclose of ~1 MiB segment can starve USB; drain 2 quiet windows
         * before fopen/baseline of the next segment (class B at rollover). */
        wait_after_seg_close();
    }
    make_room((uint32_t)WF_ROW_STRIDE + WF_FLASH_RESERVE);   // страховка (обычно место уже есть — #FW-8)
    if (!wf_row_is_current(row_epoch, s_wf_epoch)) { FSUNLOCK(); return true; }   // row of a previous recording session
    if (!s_seg_fp && wf_open_may_try(&s_open_backoff, esp_timer_get_time())) {
        s_open_row_seq = g;
        bool opened = seg_open_new();
        wf_open_result(&s_open_backoff, opened, esp_timer_get_time());
        if (opened) v6_seg_reset();
        else { s_seg_open_fail++; wf6_note_cause(&s_v6, ASWF6_F_GAP_OPEN_FAIL); }
    }
    if (!s_seg_fp) { FSUNLOCK(); return false; }
    if (s_seg_fp) {
        v6_row_pack(s_row_pack, row, dur, temp,
                    meta->dose, meta, g);   // доза посчитана один раз при захвате строки (wf_task): сегмент и export берут одно значение
        bool ok = fwrite_quiet_slices(s_seg_fp, s_row_pack, WF_ROW_STRIDE);
        if (!ok) {
            s_seg_row_err |= WF_FIN_ROW_WRITE;
            ESP_LOGE(TAG, "seg row write failed — drop segment");
            fclose(s_seg_fp); s_seg_fp = NULL;
            // #FW-61: файл ОСТАЁТСЯ на flash с уже записанными строками — значит и в
            // реестре он обязан остаться ЗАВЕРШЁННЫМ, иначе приёмник (берёт только
            // finalized) его никогда не заберёт, и кольцо сотрёт годные измерения.
            // До этой правки запись висела finalized=false навсегда: s_seg_cur здесь
            // сбрасывается, поэтому и признак «это открытый сегмент» больше не работал.
            seg_reg_close_dropped(s_seg_cur, s_seg_rows);
            wf6_note_lost(&s_v6, 1, ASWF6_F_GAP_WRITE_FAIL);
            v6_seg_finalized(WF_FIN_ROW_WRITE | WF_FIN_NOT_FINALIZED);
            s_seg_row_err = 0;
            s_seg_cur = 0xFFFFFFFFu; s_seg_rows = 0;
            s_seg_prep_done = false;
            FSUNLOCK();
            return true;
        }
        /* fwrite already landed in the FILE buffer. Never re-fwrite on lock
         * contention (would duplicate the row) — only retry fflush. */
        bool locked = false;
        for (int attempt = 0; attempt < 4 && !locked; attempt++) {
            wait_flash_quiet();
            locked = flash_quiet_writer_lock(flash_quiet_writer_lock_ticks());
        }
        if (!locked) {
            ESP_LOGW(TAG, "seg row fflush deferred (writer lock) — row kept buffered");
            v6_row_account(meta, g);
            s_seg_rows++;
            LOCK();
            s_status.flash_rows++;
            reg_update_open(s_seg_cur, s_seg_rows, seg_bytes_for_rows(s_seg_rows),
                            g + 1);  // #FW-61; #FW-19: строка g=g записана
            UNLOCK();
            FSUNLOCK();
            return true;
        }
        if (fflush(s_seg_fp) != 0) {
            s_seg_row_err |= WF_FIN_ROW_WRITE;
            ESP_LOGE(TAG, "seg row fflush failed — drop segment");
            fclose(s_seg_fp); s_seg_fp = NULL;
            seg_reg_close_dropped(s_seg_cur, s_seg_rows);   // #FW-61, см. ветку fwrite выше
            wf6_note_lost(&s_v6, 1, ASWF6_F_GAP_WRITE_FAIL);
            v6_seg_finalized(WF_FIN_ROW_WRITE | WF_FIN_NOT_FINALIZED);
            s_seg_row_err = 0;
            s_seg_cur = 0xFFFFFFFFu; s_seg_rows = 0;
            s_seg_prep_done = false;
            flash_quiet_writer_unlock();
            FSUNLOCK();
            return true;
        }
        v6_row_account(meta, g);
        s_seg_rows++;
        LOCK();
        s_status.flash_rows++;
        reg_update_open(s_seg_cur, s_seg_rows, seg_bytes_for_rows(s_seg_rows),
                            g + 1);  // #FW-61; #FW-19: строка g=g записана
        UNLOCK();
        /* #FW-63: сброс метаданных не реже WF_FSYNC_MIN_SEC — и при живом USB тоже.
         * Прежняя оговорка «fflush хватает для size-derived rows» опровергнута
         * логом платы: оборванный сегмент читался как size=0 и терялся целиком.
         * Длительность меряется и логируется при превышении 100 мс — это та самая
         * заморозка кэша, ради которой fsync когда-то и отключили; молчать о ней
         * нельзя, иначе цена правки останется непроверенной. */
        int64_t now_fs = esp_timer_get_time();
        if (wf_fsync_due(now_fs, s_seg_last_fsync_us)) {
            int64_t t0_fs = now_fs;
            if (fsync(fileno(s_seg_fp)) != 0) {
                s_seg_row_err |= WF_FIN_ROW_FSYNC;
                ESP_LOGE(TAG, "seg row fsync failed");
            }
            int64_t dt_fs = esp_timer_get_time() - t0_fs;
            s_seg_last_fsync_us = now_fs;
            if (dt_fs > 100000)
                ESP_LOGW(TAG, "seg fsync took %lld ms (row %" PRIu32 ")",
                         (long long)(dt_fs / 1000), s_seg_rows);
        }
        flash_quiet_writer_unlock();
        // #FW-8: место под хвост текущего сегмента + весь следующий освобождаем
        // ЗАРАНЕЕ, в середине сегмента. Иначе unlink 1МБ кольцом (десятки секунд
        // стираний Flash с заморозкой кэша) фазово совпадал с ролловером
        // finalize+create → USB-приём терял секундный пакет прибора → строки
        // границы сегмента получали dur 4/6 вместо 5 (тёмные полосы каждые
        // 64 строки, #VIEW-9). Разнос по фазе дробит burst; недобор среза в
        // середине, если и случится, честно ложится в поле dur (v2).
        // #FW-8-FIX (2026-08-15, P-006): было строгое `== WF_SEG_PREP_ROW` — путь
        // отложенного fflush (см. выше, `s_seg_rows++` без прохода сюда) мог перескочить
        // ровно эту строку, и триггер для сегмента не срабатывал вовсе. `>=` + защёлка
        // `s_seg_prep_done` восстанавливает exactly-once без чувствительности к пропуску
        // одной итерации. Второй, независимый путь недостижимости (interval_sec настолько
        // большой, что сегмент закрывается по возрасту раньше 32-й строки) закрыт отдельным
        // симметричным триггером ПО ВРЕМЕНИ в wf_fs_task (см. ниже).
        if (!s_seg_prep_done && s_seg_rows >= WF_SEG_PREP_ROW) {
            uint32_t rows_ahead = (WF_SEG_MAX_ROWS - s_seg_rows) + WF_SEG_MAX_ROWS;
            make_room(rows_ahead * (uint32_t)WF_ROW_STRIDE + WF_FLASH_RESERVE);
            s_seg_prep_done = true;
            (void)s_wf_epoch; /* epoch change here is fine: row already consumed */
        }
    }
    FSUNLOCK();
    return true;
}
static void wf_task(void *arg)
{
    for (;;) {
        // #FW-10: строка закрывается по живому времени ПРИБОРА (total_time_sec),
        // а не по локальному тику. vTaskDelay(iv) дрейфовал против секундной
        // сетки прибора: задержка коммита свипа (flash-запись/чтение) давала
        // пары dur 3+7 / 4+6 → мелкая полосатость яркости (счёты ∝ dur) и
        // «склейка» на границах сегментов. Опрос раз в 1 c атомарного скаляра
        // без лока; полный снимок — только при фактическом закрытии строки.
        // Прибор молчит (время не идёт) → строк нет, водопад честно стоит.
        // #FW-13 фикс №2: будимся коммитом свипа (= конец USB-burst), чтобы снапшот
        // и запись строки легли в тихое окно. Таймаут 1500 мс — fallback-тик при
        // молчащем/отключённом приборе (прежнее поведение).
        s_wf_busy = false;   /* LK-16: вне итерации — prepare_reboot может читать s_prev */
        if (s_tail_inflight) { s_tail_inflight = false; if (s_tail_done) xSemaphoreGive(s_tail_done); }   /* #RST-TAIL */
        if (s_commit_sig) xSemaphoreTake(s_commit_sig, pdMS_TO_TICKS(1500));
        else vTaskDelay(pdMS_TO_TICKS(1000));

        bool tail_force = s_tail_force;   /* #RST-TAIL */
        if (tail_force) { s_tail_force = false; s_tail_inflight = true; }
        s_wf_busy = true;    /* до проверки recording: пара с prepare_reboot (Деккер) */
        __sync_synchronize();
        if (!s_status.recording) continue;
        uint32_t iv = s_status.interval_sec;
        if (iv < WF_INTERVAL_MIN) iv = WF_INTERVAL_MIN;
        // F-4 (разбор 1c57e98): Сброс подтверждён (набор снова valid, переноса опоры нет) —
        // опора до него больше не нужна; иначе она дожила бы до следующего Сброса.
        if (s_pre_rst_valid && spectrum_get_current()->valid) {
            uint32_t rs = 0;
            spectrum_get_totals(NULL, NULL, &rs);
            if (rs == s_wf_resync_seen) s_pre_rst_valid = false;
        }
        uint32_t now_time = spectrum_get_current()->total_time_sec;
        if (!wf_tail_should_row(tail_force, now_time, s_prev_time, iv)) continue;   /* #RST-TAIL: force — хвост перед Сбросом */

        uint32_t resync_seq;
        spectrum_get_snapshot_wf(s_wf_snap, &resync_seq);
        // #AUD-DUP1: снимок автосейва — не опора первой строки (двойной счёт). Первый живой
        // снимок после restore: опора последней строки прошлой загрузки или resync без строки.
        if (s_ref_pending) {
            s_ref_pending = false;
            memcpy(s_prev, wf_ref_first_prev(s_ref_choice, s_ref_bins, s_wf_snap->bins),
                   WF_CHANNELS * sizeof(uint32_t));
            s_prev_valid = (wf_ref_first_writes_row(s_ref_choice) || s_wf_snap->valid) && wf_base_zero();   /* #AUD-RST */
            if (wf_ref_first_writes_row(s_ref_choice)) {
                s_prev_total = s_ref_hdr.prev_total;
                s_prev_time  = s_ref_hdr.prev_time;
                ESP_LOGW(TAG, "restore: first row against the last row of the previous boot (t=%" PRIu32 ")", s_prev_time);
            } else {
                s_wf_resync_seen = resync_seq;
                s_prev_total = s_wf_snap->total_counts;
                s_prev_time  = s_wf_snap->total_time_sec;
                if (s_baseline) memcpy(s_baseline, s_wf_snap->bins, WF_CHANNELS * sizeof(uint32_t));
                ESP_LOGW(TAG, "restore: no saved reference -- reference resync (t=%" PRIu32 "s), no row", s_prev_time);
                v6_resync_no_row();
                continue;
            }
        }
        // У-3: первый коммит после valid=false без подтверждённого сброса (старт без
        // current.bin, Reset не выполнен прибором) несёт ВЕСЬ набор прибора — строкой
        // он дал бы скачок (до 65535 на канал). Переносим опору, строку не пишем.
        // #AUD-RST: после Сброса до публикации снимок пуст (valid=false) — опору последней
        // строки сохраняем до того, как нулевая строка ниже её перезапишет.
        if (!s_wf_snap->valid && s_prev_valid && !s_pre_rst_valid && s_pre_rst_bins) {
            memcpy(s_pre_rst_bins, s_prev, WF_CHANNELS * sizeof(uint32_t));
            s_pre_rst_total = s_prev_total;
            s_pre_rst_time  = s_prev_time;
            s_pre_rst_valid = true;
        }
        if (resync_seq != s_wf_resync_seen) {
            s_wf_resync_seen = resync_seq;
            bool keep = s_pre_rst_valid && wf_rst_keeps_data(
                s_pre_rst_bins, s_pre_rst_total, s_pre_rst_time,
                s_wf_snap->bins, s_wf_snap->total_counts, s_wf_snap->total_time_sec,
                WF_CHANNELS);
            s_pre_rst_valid = false;
            const uint32_t *ref = keep ? s_pre_rst_bins : s_wf_snap->bins;
            memcpy(s_prev, ref, WF_CHANNELS * sizeof(uint32_t));
            s_prev_total = keep ? s_pre_rst_total : s_wf_snap->total_counts;
            s_prev_time  = keep ? s_pre_rst_time  : s_wf_snap->total_time_sec;
            s_prev_valid = (keep || s_wf_snap->valid) && wf_base_zero();
            if (!keep) {
                ESP_LOGW(TAG, "reference resync (t=%" PRIu32 "s), no row", s_prev_time);
                v6_resync_no_row();
                continue;
            }
            ESP_LOGW(TAG, "reset not confirmed, device kept its data -- row against the last row before Reset (t=%" PRIu32 "s)", s_prev_time);
        }
        if (s_wf_snap->valid) s_pre_rst_valid = false;   /* подтверждённый Сброс: опора до него не нужна */

        bool reset = (s_wf_snap->total_counts < s_prev_total);
        uint16_t sat_ch = 0; uint32_t sat_lost = 0;
        for (int i = 0; i < WF_CHANNELS; i++) {
            s_row[i]  = wf_row_delta_sat(s_wf_snap->bins[i], s_prev[i], reset, &sat_ch, &sat_lost);
            s_prev[i] = s_wf_snap->bins[i];
        }
        s_prev_total = s_wf_snap->total_counts;
        s_prev_valid = s_wf_snap->valid && wf_base_zero();   /* #AUD-RST: пустой снимок после Сброса — не опора */

        // #FW-5: реальная длительность среза = дельта живого времени прибора
        // (total_time_sec, целые секунды). reset (счётчики прибора обнулились) →
        // считать от 0. dur==0 (прибор не продвинул живое время за тик) хранится
        // как есть; потребитель (N42-экспорт) подставит номинал при делении.
        uint32_t cur_time = s_wf_snap->total_time_sec;
        bool dev_time_back = !reset && cur_time < s_prev_time;
        uint32_t dt = reset ? cur_time
                            : (cur_time >= s_prev_time ? cur_time - s_prev_time : 0);
        s_prev_time = cur_time;
        uint16_t dur = dt > 65535 ? 65535 : (uint16_t)dt;

        // #FW-41: t1 детектора на момент закрытия строки. Источник — -inf (каждые
        // 30 мин, #FW-13), поле device_info_t.t1. Пока -inf не прочитан (valid=false)
        // пишем NaN, а не struct-нулевой 0.0 — иначе ложное «0 °C».
        float temp_v;
        {
            const device_info_t *di = spectrum_get_device_info();
            if (di && di->valid && !isnan(di->t1)) {
                temp_v = di->t1;
            } else {
                uint32_t nan_bits = 0x7FC00000u;
                memcpy(&temp_v, &nan_bits, 4);
            }
        }

        /* Сброс до первой публикации: опора уже переставлена выше, нулевую строку не пишем */
        if (wf_row_skip_zero(s_wf_snap->valid, s_row, WF_CHANNELS)) {
            if (reset) s_carry_reset = true;   /* ASWF v6: DEVICE_RESET переносится на следующую строку */
            continue;
        }

        wf_row_meta_t meta;
        v6_row_meta(&meta, sat_ch, sat_lost, reset, dev_time_back);
        meta.dose = spectrogram_compute_dose_rate(s_row, dur);   // единственный расчёт дозы строки

        LOCK();
        ring_push(s_row, dur, temp_v, &meta);
        s_status.total_rows++;
        s_status.ring_count = s_count;
        uint32_t idx = s_status.total_rows - 1;
        UNLOCK();
// #FW-6: вся flash-запись вынесена в wf_fs_task. Producer лишь будит
        // consumer; решение persist и запись строки из кольца (по s_fs_flushed)
        // делает consumer. Латентность флеша больше НЕ влияет на такт набора.
        if (s_fs_sig) xSemaphoreGive(s_fs_sig);
        if (s_row_cb) s_row_cb(s_row, WF_ROW_BYTES, idx);
    }
}

static wf_row_meta_t s_fs_meta;
static void wf_fs_task(void *arg)
{
    for (;;) {
        // #FW-14: таймаут вместо portMAX_DELAY — периодическая проверка возраста
        // открытого сегмента даже без новых строк (при interval > MAX_AGE строк
        // между ролловерами нет вовсе).
        xSemaphoreTake(s_fs_sig, pdMS_TO_TICKS(s_open_backoff.fails ? 1000 : 5000));
        for (;;) {
            LOCK();
            uint32_t g = s_fs_flushed, total = s_status.total_rows;
            uint32_t row_epoch = s_wf_epoch;
            bool have = (g < total), pst = s_status.persist;
            bool lost = have && (total - g > s_capacity);
            if (have && !lost) {
                uint32_t slot = g % s_capacity;
                memcpy(s_fs_buf, s_ring + (size_t)slot * WF_CHANNELS, WF_ROW_BYTES);
                s_fs_dur  = s_dur[slot];
                s_fs_temp = s_temp[slot];   // #FW-41
                s_fs_meta = s_meta[slot];
            }
            UNLOCK();
            if (!have) break;
            if (lost) {
                FSLOCK();
                LOCK();
                uint32_t n_lost = 0;
                if (wf_row_is_current(row_epoch, s_wf_epoch)) {
                    n_lost = total - s_capacity - g;
                    s_fs_flushed = total - s_capacity;
                }
                UNLOCK();
                if (n_lost) wf6_note_lost(&s_v6, n_lost, ASWF6_F_GAP_RING);
                FSUNLOCK();
                continue;
            }
            if (!pst) {
                /* ASWF v6: persist off is a gap in the session: close the file, count the row */
                FSLOCK();
                if (wf_row_is_current(row_epoch, s_wf_epoch)) {
                    if (s_seg_fp && !seg_finalize()) { FSUNLOCK(); break; }   // файл не закрыт: строку не терять, повтор позже
                    wf6_note_lost(&s_v6, 1, ASWF6_F_GAP_PERSIST);
                }
                FSUNLOCK();
            } else if (!seg_write_row(s_fs_buf, s_fs_dur, s_fs_temp, &s_fs_meta, g, row_epoch)) {
                break;  // segment not opened: keep the row, service the delete queue, retry after a pause
            }
            LOCK(); if (wf_row_is_current(row_epoch, s_wf_epoch)) s_fs_flushed++; UNLOCK();
        }
// #HTTP-FS1: удаления по pull-ack — здесь, а не в задаче httpd (см. spectrogram_seg_delete_async).
        // Не больше ОДНОГО за проход: удаление стоит секунды (quiet_unlink_path), запись строк
        // и финализация не должны ждать всю очередь; остаток — следующим проходом (сигнал ниже).
        wf_del_req_t dr;
        if (s_del_q && xQueueReceive(s_del_q, &dr, 0) == pdTRUE) {
            if (dr.epoch != s_wf_epoch)
                ESP_LOGW(TAG, "seg_delete: seg_%05" PRIu32 " ack of previous session dropped", dr.idx);
            else if (!spectrogram_seg_delete(dr.idx))
                ESP_LOGW(TAG, "seg_delete: seg_%05" PRIu32 " not deleted (open/pinned/absent)", dr.idx);
            if (uxQueueMessagesWaiting(s_del_q)) xSemaphoreGive(s_fs_sig);
        }
        // #FW-14: финализация по возрасту — 64 строки ИЛИ 10 мин (WATERFALL.md),
        // чтобы при больших интервалах файл не висел открытым часами и приёмник
        // мог его забрать. Без патча шапки это только fsync+fclose (дёшево).
        FSLOCK();
        // #FW-8-FIX (2026-08-15, P-006): симметричный триггер make_room ПО ВРЕМЕНИ —
        // половина возраста сегмента, а не только половина строк. Строковый триггер
        // в seg_write_row (s_seg_rows >= WF_SEG_PREP_ROW) недостижим, когда interval_sec
        // настолько велик, что возрастная финализация ниже срабатывает раньше 32-й
        // строки (interval_sec > WF_SEG_MAX_AGE_SEC/(WF_SEG_PREP_ROW-1) ≈ 19 c) — тогда
        // освобождение места откладывалось на «страховку» в самом write-пути и совпадало
        // по фазе с HTTP (issue wf-recorder#1, серии 503). Этот путь не зависит от числа
        // строк вовсе — считает только время, поэтому закрывает случай целиком.
        if (s_seg_fp && !s_seg_prep_done &&
            (esp_timer_get_time() - s_seg_opened_uptime_us)
                >= (int64_t)WF_SEG_MAX_AGE_SEC * 1000000 / 2) {
            /* Запрашиваем РОВНО столько же, сколько запросила бы синхронная
             * «страховка» в пути записи строки (см. выше, тот же
             * WF_ROW_STRIDE + WF_FLASH_RESERVE). Смысл #FW-8 — сдвинуть стирание
             * по ФАЗЕ прочь от записи строки и обслуживания HTTP, а НЕ освободить
             * больше места: любой лишний резерв превращается в снос ещё не
             * выгруженных сегментов, то есть в потерю данных потребителя
             * (wf-recorder#1). Поэтому объём вытеснения остаётся ровно таким же,
             * каким был бы без этого триггера, — меняется только момент.
             * Резервировать «на весь следующий сегмент» здесь нельзя: следующий
             * сегмент получит собственный вызов по своему таймеру. */
            make_room((uint32_t)WF_ROW_STRIDE + WF_FLASH_RESERVE);
            s_seg_prep_done = true;
        }
        if (s_seg_fp &&
            (esp_timer_get_time() - s_seg_opened_uptime_us)
                >= (int64_t)WF_SEG_MAX_AGE_SEC * 1000000) {
            seg_finalize();
            wait_after_seg_close();
        }
        FSUNLOCK();
    }
}
void spectrogram_get_status(wf_status_t *out)
{
    if (!out) return;
    LOCK();
    *out = s_status;
    // #FW-21: elapsed_sec из монотонных часов — честная длительность сессии,
    // не зависит от NTP/started_at. Клиент показывает это число напрямую (F5
    // не сбрасывает: значение живёт на плате, не в памяти вкладки).
    if (s_status.recording && s_started_uptime_us > 0) {
        int64_t d = (esp_timer_get_time() - s_started_uptime_us) / 1000000;
        out->elapsed_sec = (d > 0) ? (uint32_t)d : 0;
    } else {
        out->elapsed_sec = 0;
    }
    // ASWF v6: счётчики целостности
    out->rec_session = s_v6.rec_session;
    out->rows_lost = wf6_sat_add(s_v6.rows_lost_total, 0);
    out->seg_open_fail = s_seg_open_fail;
    out->fin_err = s_last_fin_err;
    out->sat_rows = s_sat_rows;
    out->sat_lost = s_sat_lost_total;
    out->tail_lost = s_tail_lost;
    out->resync_no_row = s_resync_no_row;
    out->seg_evicted_delivered = s_seg_evicted_delivered;
    out->cleared_segs = s_cleared_segs;
    UNLOCK();
}
bool spectrogram_is_recording(void)
{
    return s_status.recording;
}

void spectrogram_restore(void)
{
    if (!s_status.ready) return;

    // Всегда сверить каталог сегментов (восстановить s_seg_next/seg_count,
    // пропатчить недописанные, удалить пустые).
    FSLOCK();
    seg_reconcile();
    FSUNLOCK();

    // #AUD-DUP1: опора последней строки прошлой загрузки (wf_ref.bin) — прочитать и удалить.
{
    s_ref_choice = WF_REF_FORCE_RESYNC;
    s_ref_pending = false;
    if (s_ref_bins == NULL) {
        s_ref_bins = heap_caps_malloc(WF_CHANNELS * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    }

    FILE *rf = fopen(WF_REF_FILE, "rb");
    if (rf) {
        size_t rbytes = fread(&s_ref_hdr, 1, sizeof(s_ref_hdr), rf);
        if (rbytes == sizeof(s_ref_hdr) && s_ref_bins) {
            rbytes += fread(s_ref_bins, 1, WF_CHANNELS * sizeof(uint32_t), rf);
        }
        if (fgetc(rf) != EOF) rbytes++; /* файл длиннее ожидаемого — не проходит проверку */
        fclose(rf);

        s_ref_choice = wf_ref_pick(&s_ref_hdr, s_ref_bins, rbytes, WF_CHANNELS, boot_config_get_session());
        ESP_LOGW(TAG, "restore: wf_ref.bin %s (%u B)", s_ref_choice == WF_REF_USE_FILE ? "accepted" : "rejected", (unsigned)rbytes);
    }

    unlink(WF_REF_FILE); /* годна ровно на одну загрузку */
}

    FILE *f = fopen(WF_STATE, "rb");
    if (!f) return;                          // нет persist-состояния — чистый старт
    wf_state_t st;
    size_t rd = fread(&st, 1, sizeof(st), f);
    fclose(f);
    if (rd != sizeof(st) || st.magic != WF_STATE_MAGIC) return;
    if (!st.active || !st.persist) return;   // запись была остановлена — не возобновляем

    // Возобновляем запись в НОВЫЙ сегмент (wf_task откроет лениво на первом тике).
    spectrum_get_snapshot_wf(s_snap, &s_wf_resync_seen);   // У-3: опора и счётчик одним снимком
    // v3: baseline при resume — накопительный спектр на момент последней строки прошлой
    // загрузки (#AUD-DUP1: опора из wf_ref.bin), иначе — снимок; при resync его переставит wf_task.
    const uint32_t *src = (s_ref_choice == WF_REF_USE_FILE) ? s_ref_bins : s_snap->bins;
    if (s_baseline && src) {
        for (int i = 0; i < WF_CHANNELS; i++) s_baseline[i] = src[i];
    } /* при resync baseline переставит wf_task на первом живом снимке */

    bool b0 = wf_base_zero();   /* F-3: SPEC_LOCK — не под LOCK() */
    v6_new_session(true);   // ASWF v6: восстановление после перезагрузки = новая сессия (биты 5 и 7); seg_reconcile уже отработал
    LOCK();
    memcpy(s_prev, s_snap->bins, WF_CHANNELS * sizeof(uint32_t));
    s_prev_total          = s_snap->total_counts;
    s_prev_time           = s_snap->total_time_sec;   /* до первого живого снимка гейт времени идёт по автосейву, как раньше */
    s_prev_valid          = s_snap->valid && b0;   /* #AUD-RST */
    s_pre_rst_valid       = false;
    s_ref_pending = true;                             /* опору подставит wf_task на первом живом снимке */
    s_head = 0; s_count = 0;
    s_status.ring_count   = 0;
    s_status.total_rows   = 0;     // счётчик ТЕКУЩЕЙ сессии записи (с момента возобновления)
    s_fs_flushed          = 0;     // #FW-6: consumer стартует с нуля
    s_status.flash_rows   = 0;
    s_status.flash_full   = false;
    s_status.persist      = (st.persist != 0);
    s_status.interval_sec = st.interval_sec;
    s_status.started_at   = (time_t)st.started_at;
    s_started_uptime_us   = esp_timer_get_time();  // #FW-21: новая сессия по счёту строк
    s_status.recording    = true;
    UNLOCK();
    ESP_LOGW(TAG, "restore: resumed recording in new segment, interval=%" PRIu32 "s",
             (uint32_t)st.interval_sec);
}
// #P-024: чинится только RAM-якорь s_status.started_at (сессия / N42 кольца).
// s_seg_opened_uptime_us монотонный — скачок time(NULL) его не трогает.
void spectrogram_time_synced(void)
{
    bool corrected = false;
    time_t new_started_at = 0;
    LOCK();
    if (s_status.recording && s_status.started_at < (time_t)WF_SANE_EPOCH) {
        int64_t elapsed_us = esp_timer_get_time() - s_started_uptime_us;
        new_started_at = time(NULL) - (time_t)(elapsed_us / 1000000);
        s_status.started_at = new_started_at;
        corrected = true;
    }
    UNLOCK();
    if (corrected) {
        ESP_LOGW(TAG, "FW-23: started_at corrected after SNTP sync -> %ld", (long)new_started_at);
        write_state(true);   // #REC-6: сохранить исправленный якорь на случай ребута
    }
}

int spectrogram_start(void)
{
    if (!s_status.ready) return -1;
    // #AUD-DUP1 (замечание Codeaudit 1): новая сессия — опора прошлой загрузки/подготовки
    // к ребуту больше не годится (иначе авария до автосейва дала бы двойной счёт).
    s_ref_pending = false;
    unlink(WF_REF_FILE);

    // #WF-1: остановить producer и дождаться дренажа consumer ДО сброса
    // счётчиков. Иначе consumer в окне между UNLOCK и FSLOCK внутри
    // seg_write_row допишет строку СТАРОЙ сессии в НОВЫЙ сегмент, а его
    // s_fs_flushed++ «съест» строку 0 новой. Ждать надо ДО FSLOCK: consumer
    // сам берёт FSLOCK в seg_write_row, ожидание под FSLOCK не сойдётся.
    // 100 мс — на завершение in-flight итерации producer (recording
    // проверяется без лока в начале итерации). Bounded, образец — stop().
    LOCK();
    s_status.recording = false;
    UNLOCK();
    vTaskDelay(pdMS_TO_TICKS(100));
    if (s_fs_sig) xSemaphoreGive(s_fs_sig);
    for (int i = 0; i < 60; i++) {
        LOCK(); bool drained = (s_fs_flushed >= s_status.total_rows); UNLOCK();
        if (drained) break;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    spectrum_get_snapshot_wf(s_snap, &s_wf_resync_seen);   // У-3: опора и счётчик одним снимком
    bool b0 = wf_base_zero();              // F-3: SPEC_LOCK — не под FSLOCK/LOCK
    FSLOCK();
    for (int i = 0; i < 6 && s_seg_fp; i++) {       // закрыть огрызок от прошлой записи
        if (!seg_finalize()) ESP_LOGE(TAG, "start: previous segment finalize failed");
    }
    if (s_seg_fp) {   // финализация не удалась 6 раз: закрыть без неё, иначе строки новой сессии попадут в файл прошлой
        ESP_LOGE(TAG, "start: previous segment abandoned (not finalized)");
        fclose(s_seg_fp); s_seg_fp = NULL;
        seg_reg_close_dropped(s_seg_cur, s_seg_rows);
        v6_seg_finalized(WF_FIN_NOT_FINALIZED);
        s_seg_cur = 0xFFFFFFFFu; s_seg_rows = 0;
        s_seg_prep_done = false; s_seg_row_err = 0;
    }
    // ASWF v6: строки прошлой сессии, не дописанные за время ожидания, затем новая сессия
    LOCK();
    uint32_t unwritten = s_status.total_rows > s_fs_flushed ? s_status.total_rows - s_fs_flushed : 0;
    UNLOCK();
    v6_end_session(unwritten, false);
    // v3: снимок накопительного спектра → baseline секция каждого сегмента.
    // Под FSLOCK: писатель не должен читать baseline, пока он меняется.
    if (s_baseline) memcpy(s_baseline, s_snap->bins, WF_CHANNELS * sizeof(uint32_t));
    LOCK();
    memcpy(s_prev, s_snap->bins, WF_CHANNELS * sizeof(uint32_t));
    s_prev_total        = s_snap->total_counts;
    s_prev_time         = s_snap->total_time_sec;   // #FW-5: база для дельты длительности
    s_prev_valid        = s_snap->valid && b0;   // #AUD-RST
    s_pre_rst_valid     = false;
    s_head              = 0;
    s_count             = 0;
    s_status.ring_count = 0;
    s_status.total_rows = 0;
    s_fs_flushed        = 0;     // #FW-6: consumer стартует с нуля
    s_status.flash_full = false;
    s_status.flash_rows = 0;
    s_status.started_at = time(NULL);
    s_started_uptime_us = esp_timer_get_time();  // #FW-21: монотонная база elapsed_sec
    s_status.recording  = true;            // старые сегменты НЕ трогаем (монотонный индекс)
    v6_new_session(false);                 // ASWF v6: rec_session и эпоха меняются под одним LOCK (export видит их согласованно)
    reg_clear_ranges();                    // #FW-19: нумерация строк сессии снова с 0
    s_wf_epoch++;
    UNLOCK();
    FSUNLOCK();

    write_state(true);   // #REC-6: пометить «запись активна» для возобновления после ребута
    ESP_LOGI(TAG, "recording started, interval=%" PRIu32 "s persist=%d",
             s_status.interval_sec, s_status.persist);
    return 0;
}
int spectrogram_stop(void)
{
    LOCK();
    s_status.recording = false;
    s_started_uptime_us = 0;   // #FW-21: сессия окончена — elapsed_sec → 0
    UNLOCK();

    // #FW-6: дождаться, пока consumer допишет хвост строк из кольца (он —
    // единственный писатель), затем финализировать. Bounded (≤60с): при
    // зависшем FS не блокируемся навсегда.
    if (s_fs_sig) xSemaphoreGive(s_fs_sig);
    for (int i = 0; i < 60; i++) {
        LOCK(); bool drained = (s_fs_flushed >= s_status.total_rows); UNLOCK();
        if (drained) break;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    FSLOCK();
    seg_finalize();      // закрыть текущий сегмент как валидный .aswf
    FSUNLOCK();

    write_state(false);  // #REC-6: запись остановлена — ребут НЕ должен возобновлять
    ESP_LOGI(TAG, "recording stopped, flash_rows=%" PRIu32, s_status.flash_rows);
    return 0;
}

// #FW-55 (P-016): закрыть открытый сегмент ПЕРЕД штатным ребутом/OTA.
// Строки пишутся без fsync (по дизайну #FW-8: sync на строку = class-B
// заморозка флеша), поэтому LittleFS не обновляет размер в inode: файл
// остаётся size=0, и seg_reconcile сносит его как пустой. Замер 2026-08-18:
// 41 записанная строка -> size=0 -> DROP, освободилось 925 696 Б занятых
// блоков. Здесь мы платим одну финализацию (она и делает fsync) за
// сохранность до 64 строк (на interval=180 — до 3,2 часа измерений).
// write_state НЕ трогаем: на флеше должно остаться active=true, иначе
// после ребута запись не возобновится (#REC-6).
// Потерю питания это не закрывает — только штатный путь перезагрузки.
// #AUD-DUP1: опора последней записанной строки (s_prev) — в файл; restore следующей
// загрузки берёт её вместо снимка автосейва. Только при штатной перезагрузке.
static void wf_ref_save(void) {
    wf_ref_hdr_t h = {0};
    h.magic        = WF_REF_MAGIC;
    h.channels     = WF_CHANNELS;
    /* 1.2.31: ЖИВОЕ значение NVS, не boot_config_get_boot_session(): Сброс между этим
     * сохранением и esp_restart даёт cur = S+2 -> resync (безопасно); кеш загрузки дал бы
     * ложный отказ после любого Сброса за загрузку. */
    h.boot_session = boot_config_get_session();

    LOCK();
    h.prev_total   = s_prev_total;
    h.prev_time    = s_prev_time;
    UNLOCK();

    h.sum = wf_ref_checksum(&h, s_prev, WF_CHANNELS);

    FILE *f = fopen(WF_REF_TMP, "wb");
    bool ok = (f != NULL);
    if (ok) {
        ok = (fwrite(&h, sizeof(h), 1, f) == 1);
        if (ok && s_prev) {
            ok = (fwrite(s_prev, sizeof(uint32_t), WF_CHANNELS, f) == WF_CHANNELS);
        } else {
            ok = false;
        }
        ok = (fclose(f) == 0) && ok;
    }

    if (ok) {
        unlink(WF_REF_FILE);
        ok = (rename(WF_REF_TMP, WF_REF_FILE) == 0);
    }

    if (!ok) {
        unlink(WF_REF_TMP);
        ESP_LOGE(TAG, "prepare_reboot: reference NOT saved (errno=%d)", errno);
        return;
    }

    ESP_LOGW(TAG, "prepare_reboot: reference saved (total=%" PRIu32 " t=%" PRIu32 ")", h.prev_total, h.prev_time);
}

// #RST-TAIL (1.2.30): закрыть внеочередную строку (хвост с последней записанной строки до «сейчас») ПЕРЕД отправкой
// -rst прибору: по команде прибор обнуляет счётчики, и хвост (до одного шага записи) иначе пропадал.
// true — строка закрыта либо хвоста нет (запись не идёт/не инициализировано); false — таймаут: Сброс всё равно
// выполняется, хвост теряется как раньше.
bool spectrogram_flush_tail(uint32_t timeout_ms)
{
    if (!s_tail_mtx || !s_tail_done || !s_commit_sig || !s_status.recording) return true;
    if (xSemaphoreTake(s_tail_mtx, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return false;
    xSemaphoreTake(s_tail_done, 0);          // сбросить устаревший сигнал прежнего вызова
    s_tail_force = true;
    xSemaphoreGive(s_commit_sig);            // разбудить wf_task вне очереди
    bool ok = xSemaphoreTake(s_tail_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
    if (!ok) {
        s_tail_force = false;                // wf_task не успел — не оставлять флаг на потом
        LOCK();
        s_tail_lost++;                       // ASWF v6: хвост перед Сбросом потерян
        s_pending_flags |= ASWF6_F_GAP_TAIL_LOST;
        UNLOCK();
    }
    xSemaphoreGive(s_tail_mtx);
    if (!ok) ESP_LOGW(TAG, "flush_tail: timeout %" PRIu32 " ms -- reset goes without the tail row", timeout_ms);
    return ok;
}

void spectrogram_prepare_reboot(void)
{
    if (!s_status.ready) return;

    LOCK();
    bool was_rec = s_status.recording;
    s_status.recording = false;
    UNLOCK();

    if (was_rec) {
        /* LK-16/LK-14 (Codeaudit): дождаться выхода wf_task из итерации — wf_ref_save ниже
         * читает s_prev без LOCK; прежние 100 мс держались только на времени итерации. */
        __sync_synchronize();
        for (int i = 0; i < 200 && s_wf_busy; i++) vTaskDelay(pdMS_TO_TICKS(10));
        if (s_wf_busy) ESP_LOGW(TAG, "prepare_reboot: wf_task still in iteration after 2 s");
        if (s_fs_sig) xSemaphoreGive(s_fs_sig);

        for (int i = 0; i < 30; i++) {
            LOCK();
            bool drained = (s_fs_flushed >= s_status.total_rows);
            UNLOCK();
            if (drained) break;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    bool fin_ok = false;
    for (int i = 0; i < 6; i++) {
        if (i) vTaskDelay(pdMS_TO_TICKS(250));
        if (s_fs_lock && xSemaphoreTake(s_fs_lock, pdMS_TO_TICKS(i ? 1000 : 5000)) != pdTRUE) {
            ESP_LOGE(TAG, "prepare_reboot: FS lock busy, open segment left as is");
            break;
        }
        if (s_seg_fp) {
            ESP_LOGW(TAG, "prepare_reboot: finalizing open segment (%" PRIu32 " rows)", s_seg_rows);
            seg_finalize();
        }
        bool left = (s_seg_fp != NULL);
        FSUNLOCK();
        if (!left) {
            fin_ok = true;
            break;
        }
    }
    if (!fin_ok) ESP_LOGE(TAG, "prepare_reboot: open segment NOT finalized");
    // ASWF v6: в NVS — сколько строк этой сессии не дописано (или что сегмент не финализирован)
    if (was_rec && s_fs_lock && xSemaphoreTake(s_fs_lock, pdMS_TO_TICKS(2000)) == pdTRUE) {
        LOCK();
        uint32_t unwritten = s_status.total_rows > s_fs_flushed ? s_status.total_rows - s_fs_flushed : 0;
        UNLOCK();
        v6_end_session(unwritten, true);
        FSUNLOCK();
    }

    if (was_rec) wf_ref_save(); /* #AUD-DUP1: опора последней строки — для первой строки следующей загрузки */
}
/* #FW-65: leftover after a failed clear — rebuild registry/counters/next
 * WITHOUT unlinking (no walk mutation). (под s_fs_lock)
 * Н3 (раунд 2): [g0,g1) уцелевших сегментов текущей сессии берутся из реестра
 * ДО очистки (снимок rb_prev), а не пересчитываются подряд от 0 — иначе при
 * уцелевших файлах прежней сессии или одном хвосте текущей экспорт n42 терял
 * строки кольца. static — не стек (httpd), вызов только под FSLOCK. */
static void seg_rebuild_counters_from_disk(void)
{
    static wf_seg_range_snap_t rb_prev[WF_REG_CAP];
    int n_prev = 0;
    DIR *d = opendir(WF_SEG_DIR);
    uint32_t maxidx = 0, completed = 0, flash_rows = 0;
    bool any = false;
    LOCK();
    for (int i = 0; i < WF_REG_CAP; i++) {
        if (!s_seg_reg[i].valid) continue;
        rb_prev[n_prev].idx = s_seg_reg[i].idx;
        rb_prev[n_prev].g0 = s_seg_reg[i].g0;
        rb_prev[n_prev].g1 = s_seg_reg[i].g1;
        n_prev++;
    }
    reg_clear_all();
    UNLOCK();
    if (!d) {
        if (errno == ENOENT) {
            LOCK();
            s_status.seg_count = 0;
            UNLOCK();
            s_seg_next = 0;
        }
        return;
    }
    struct dirent *e;
    char p[80];
    while ((e = readdir(d)) != NULL) {
        uint32_t idx;
        if (!seg_name_index(e->d_name, &idx)) continue;
        snprintf(p, sizeof(p), WF_SEG_DIR "/%.32s", e->d_name);
        struct stat sb;
        if (stat(p, &sb) != 0) continue;
        FILE *f = fopen(p, "rb");
        if (!f) continue;
        uint32_t stride = seg_detect_stride(f);
        long poff = seg_payload_offset(f);
        long payload = (long)sb.st_size - poff;
        uint32_t rows = payload > 0 ? (uint32_t)(payload / stride) : 0;
        uint32_t rseq = 0;
        int64_t rstart = 0;
        if (rows == 0) {
            /* same as seg_reconcile: zero-row stubs are not live segments.
             * rebuild does not unlink. */
            fclose(f);
            continue;
        }
        seg_read_ids_open(f, &rseq, &rstart);
        fclose(f);
        LOCK();
        int ri = reg_find(idx);
        if (ri < 0) ri = reg_free_slot();
        if (ri >= 0)   // У6: разметка записи (Н3: диапазон из снимка) — чистая, host-тест
            wf_seg_rebuild_entry(&s_seg_reg[ri], idx, rseq, rstart, rows, (uint32_t)sb.st_size,
                                 (uint32_t)WF_SEG_HEADER + (uint32_t)WF_BASELINE_BYTES, rb_prev, n_prev);
        else
            ESP_LOGW(TAG, "seg registry full (%d), seg_%05" PRIu32 " not tracked", WF_REG_CAP, idx);
        UNLOCK();
        completed++;
        flash_rows += rows;
        if (!any || idx > maxidx) { maxidx = idx; any = true; }
    }
    closedir(d);
    if (any)
        s_seg_next = maxidx + 1;
    LOCK();
    s_status.seg_count = completed;
    /* leftover inventory, not a session-monotonic increment */
    s_status.flash_rows = flash_rows;
    UNLOCK();
}

int spectrogram_clear(void)
{
    FSLOCK();
    LOCK();
    if (s_status.recording) { UNLOCK(); FSUNLOCK(); return -1; }
    UNLOCK();

    /* Writers/uploader see the epoch change before any unlink. */
    LOCK();
    s_wf_epoch++;
    UNLOCK();
    spectrogram_clear_begin_pending();

    if (s_seg_fp) { fclose(s_seg_fp); s_seg_fp = NULL; }
    s_seg_cur    = 0xFFFFFFFFu;
    s_seg_zombie = 0xFFFFFFFFu;
    s_seg_rows = 0;
    s_seg_prep_done = false;

    uint32_t pinned_before = s_seg_pinned;
    /* Offload may hold fopen on the pinned file. Wait without FSLOCK so
     * offload_done / cancel can unpin. LittleFS has no EBUSY on unlink. */
    if (pinned_before != 0xFFFFFFFFu) {
        FSUNLOCK();
        for (int i = 0; i < 50; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            FSLOCK();
            bool still = (s_seg_pinned != 0xFFFFFFFFu);
            FSUNLOCK();
            if (!still) break;
        }
        FSLOCK();
        LOCK();
        bool rec_again = s_status.recording;
        UNLOCK();
        if (rec_again || s_seg_fp != NULL) {
            spectrogram_clear_end_pending();
            FSUNLOCK();
            return -1;
        }
    }

    uint32_t cl_count, cl_min, cl_max;
    v6_clear_range(&cl_count, &cl_min, &cl_max);   // ASWF v6: диапазон seg_seq стираемых сегментов
    int del_rc = seg_delete_all();
    int legacy_fail = 0;
    if (unlink(WF_DATA) != 0 && errno != ENOENT) legacy_fail = 1;
    if (unlink(WF_META) != 0 && errno != ENOENT) legacy_fail = 1;
    if (unlink(WF_STATE) != 0 && errno != ENOENT) legacy_fail = 1;

    int left = seg_count_on_disk();
    if (del_rc != 0 || left < 0 || left > 0 || legacy_fail) {
        ESP_LOGW(TAG, "FW-65: clear incomplete del=%d left=%d legacy=%d",
                 del_rc, left, legacy_fail);
        seg_rebuild_counters_from_disk();
        spectrogram_clear_end_pending();
        FSUNLOCK();
        return -2;
    }

    LOCK();
    s_head              = 0;
    s_count             = 0;
    s_status.ring_count = 0;
    s_status.total_rows = 0;
    s_fs_flushed        = 0;     // #FW-6: consumer стартует с нуля
    s_status.flash_rows = 0;
    s_status.flash_full = false;
    s_status.seg_count  = 0;
    reg_clear_all();             // #FW-60: файлов нет — реестр пуст
    s_status.seg_lost   = 0;     // #FW-57
    s_status.seg_evicted = 0;    // #FW-56
    s_started_uptime_us = 0;     // #FW-21
    UNLOCK();

    if (s_seg_pinned == pinned_before)
        s_seg_pinned = 0xFFFFFFFFu;
    s_seg_next = 0;
    s_seg_open_fail = 0;                           // ASWF v6: счётчик /status обнуляется Clear, как остальные
    v6_on_cleared(cl_count, cl_min, cl_max);       // ASWF v6: бит CLEARED + диапазон в blob, новая сессия
    spectrogram_clear_end_pending();
    FSUNLOCK();

    {
        nvs_handle_t nh;
        if (nvs_open(WF_SETTINGS_NS, NVS_READWRITE, &nh) == ESP_OK) {
            nvs_set_u32(nh, "seg_evict", 0);
            nvs_set_u32(nh, "seg_lost", 0);
            nvs_commit(nh);
            nvs_close(nh);
        }
    }

    ESP_LOGI(TAG, "waterfall cleared");
    return 0;
}
void spectrogram_set_interval(uint32_t sec)
{
    if (sec < WF_INTERVAL_MIN) sec = WF_INTERVAL_MIN;
    if (sec > WF_INTERVAL_MAX) sec = WF_INTERVAL_MAX;
    LOCK(); s_status.interval_sec = sec; bool rec = s_status.recording; bool ps = s_status.persist; UNLOCK();
    settings_save(sec, ps);   // #FW-15: настройка переживает ребут и clr_wf (NVS)
    // #FW-15: смена интервала посреди записи обязана попасть и в WF_STATE —
    // иначе restore после ребута поднимет интервал, записанный на старте записи.
    if (rec) write_state(true);
}

void spectrogram_set_persist(bool on)
{
    LOCK(); s_status.persist = on; bool rec = s_status.recording; uint32_t iv = s_status.interval_sec; UNLOCK();
    settings_save(iv, on);        // #FW-15: настройка переживает ребут и clr_wf (NVS)
    if (rec) write_state(true);   // #FW-15: как и интервал — в persist-состояние
}

void spectrogram_set_row_cb(wf_row_cb_t cb)
{
    s_row_cb = cb;
}

size_t spectrogram_copy_window(uint16_t *dst, size_t max_rows, uint32_t *first_total_index)
{
    LOCK();
    size_t n = s_count;
    if (n > max_rows) n = max_rows;
    size_t start = ((size_t)s_head + s_capacity - n) % s_capacity;
    for (size_t i = 0; i < n; i++) {
        size_t ri = (start + i) % s_capacity;
        memcpy(dst + i * WF_CHANNELS, s_ring + ri * WF_CHANNELS, WF_ROW_BYTES);
    }
    if (first_total_index) *first_total_index = s_status.total_rows - (uint32_t)n;
    UNLOCK();
    return n;
}

// #FW-5: реальные длительности (сек) до max_rows новейших строк кольца,
// выровненные с spectrogram_copy_window/stream_window (старейшая из окна первой).
// Возвращает число записанных элементов. 0 в элементе = device-время не
// продвинулось (потребитель подставит номинал).
size_t spectrogram_copy_window_durations(uint16_t *dst, size_t max_rows)
{
    LOCK();
    size_t n = s_count;
    if (n > max_rows) n = max_rows;
    size_t start = ((size_t)s_head + s_capacity - n) % s_capacity;
    for (size_t i = 0; i < n; i++) {
        size_t ri = (start + i) % s_capacity;
        dst[i] = s_dur[ri];
    }
    UNLOCK();
    return n;
}

// #FW-41: температуры детектора (t1, °C) до max_rows новейших строк кольца,
// выровненные с spectrogram_copy_window/stream_window (старейшая из окна первой).
// NaN в элементе = на момент строки прибор ещё не прислал -inf (T неизвестна).
size_t spectrogram_copy_window_temps(float *dst, size_t max_rows)
{
    LOCK();
    size_t n = s_count;
    if (n > max_rows) n = max_rows;
    size_t start = ((size_t)s_head + s_capacity - n) % s_capacity;
    for (size_t i = 0; i < n; i++) {
        size_t ri = (start + i) % s_capacity;
        dst[i] = s_temp[ri];
    }
    UNLOCK();
    return n;
}

// #FW-19 (sweep-A): снимок для экспорта n42 полной истории — реестр, статус, длительности
// окна кольца и эпоха под ОДНИМ LOCK: диапазоны [g0,g1) реестра и окно кольца обязаны
// относиться к одному моменту, иначе план выдачи задвоит или потеряет строки.
int spectrogram_export_snapshot(wf_seg_reg_t *reg, int reg_cap, uint16_t *durs,
                                size_t dur_cap, wf_status_t *st, uint32_t *epoch)
{
    LOCK();
    int n = (reg && reg_cap > 0) ? reg_snapshot_locked(reg, reg_cap) : 0;
    if (st) { *st = s_status; st->rec_session = s_v6.rec_session; }   // s_status.rec_session никем не заполняется: брать из писателя
    if (epoch) *epoch = s_wf_epoch;
    if (durs && s_dur && s_capacity) {       // не готов (PSRAM) — длительностей нет, 0 = номинал
        size_t cnt = s_count < dur_cap ? s_count : dur_cap;
        size_t start = ((size_t)s_head + s_capacity - s_count) % s_capacity;
        for (size_t i = 0; i < cnt; i++) durs[i] = s_dur[(start + i) % s_capacity];
    }
    UNLOCK();
    return n;
}
size_t spectrogram_stream_window(uint16_t *bounce, size_t max_rows,
                                 uint32_t *first_total_index,
                                 wf_emit_cb_t emit, void *ctx)
{
    // Снимок параметров окна под локом.
    LOCK();
    size_t n = s_count;
    if (max_rows && n > max_rows) n = max_rows;
    size_t start = ((size_t)s_head + s_capacity - n) % s_capacity;
    if (first_total_index) *first_total_index = s_status.total_rows - (uint32_t)n;
    UNLOCK();

    // Построчно: копия под локом в bounce, emit() — вне лока.
    // P3-5: окно — снимок best-effort. Если во время длинной выгрузки идёт
    // запись (wf_task пушит новые строки), кольцо может прокрутиться, и строки
    // у хвоста окна будут перезаписаны более свежими до того, как мы их скопируем.
    // Для мониторингового экспорта это приемлемо (а не строгий консистентный срез).
    for (size_t i = 0; i < n; i++) {
        LOCK();
        size_t ri = (start + i) % s_capacity;
        memcpy(bounce, s_ring + ri * WF_CHANNELS, WF_ROW_BYTES);
        UNLOCK();
        if (emit && !emit(ctx, bounce, WF_ROW_BYTES)) return i;
    }
    return n;
}

// #FW-19 (sweep-A): строка кольца по ГЛОБАЛЬНОМУ индексу g (как total_rows). Новейшая
// строка g = total_rows-1 лежит в слоте s_head-1, строка g — на (total_rows-g) слотов
// раньше. Кольцо успело перезаписать строку или сброшено start/clear — false.
bool spectrogram_copy_ring_row(uint32_t g, uint32_t epoch, uint16_t *dst)
{
    bool ok = false;
    LOCK();
    uint32_t total = s_status.total_rows;
    if (dst && s_ring && epoch == s_wf_epoch && s_capacity && g < total && total - g <= s_count) {
        size_t slot = ((size_t)s_head + s_capacity - (size_t)(total - g)) % s_capacity;
        memcpy(dst, s_ring + slot * WF_CHANNELS, WF_ROW_BYTES);
        ok = true;
    }
    UNLOCK();
    return ok;
}

const char *spectrogram_seg_dir(void)
{
    return WF_SEG_DIR;
}

/* #FW-61: spectrogram_seg_open_index() УДАЛЕНА. Единственным потребителем был листинг
   сегментов, а функция берёт s_fs_lock без таймаута — обработчик LIVE-полосы вставал на
   секунды на ролловере. Признак открытого сегмента теперь берётся из RAM-реестра
   (finalized == false), обращения к файловой подсистеме не требуется.
   Оставлять её «на всякий случай» опаснее, чем удалить: следующий читатель почини́т
   листинг обратно через неё и молча вернёт ту же блокировку. */

// ----------------------------------------------------------------------------
//  #REC-11-A2: координация выгрузки с кольцом keep-last (под s_fs_lock).
//  claim → pin старейшего завершённого сегмента (кольцо его не удалит);
//  done  → удалить с Flash после подтверждённого 2xx; release → снять пин (retry).
// ----------------------------------------------------------------------------

bool spectrogram_offload_claim(uint32_t *idx_out, char *name_out, size_t name_cap,
                               char *path_out, size_t path_cap, long *size_out)
{
    bool got = false;
    FSLOCK();
    // #REC-12 (sweep-A): зомби, который сейчас читает HTTP-слой, не трогаем — останется
    // зомби до следующего claim.
    if (s_seg_zombie != 0xFFFFFFFFu && pin_unlink_begin(s_seg_zombie)) {
        uint32_t z = s_seg_zombie;
        char zp[80];
        seg_path(zp, sizeof(zp), z);
        FSUNLOCK();
        bool removed = quiet_unlink_path(zp);
        FSLOCK();
        pin_unlink_end(z);
        if (removed && s_seg_zombie == z) {
            LOCK();
            if (s_status.seg_count) s_status.seg_count--;
            s_status.flash_full = false;
            reg_remove(z);          // #FW-61: СЕДЬМАЯ точка инварианта, пропущенная в #FW-60
            UNLOCK();
            s_seg_zombie = 0xFFFFFFFFu;
            ESP_LOGI(TAG, "offload_claim: zombie seg_%05" PRIu32 " unlinked", z);
        }
    }
    if (s_seg_pinned == 0xFFFFFFFFu) {                 // не заняты другой выгрузкой
        uint32_t oldest = seg_oldest_completed(true);  /* skip zombie — no re-upload */
        if (oldest != 0xFFFFFFFFu) {
            char p[80];
            seg_path(p, sizeof(p), oldest);
            struct stat sb;
            if (stat(p, &sb) == 0 && (long)sb.st_size > WF_SEG_HEADER) {
                s_seg_pinned = oldest;
                if (idx_out)  *idx_out  = oldest;
                if (name_out) snprintf(name_out, name_cap, "seg_%05" PRIu32 ".aswf", oldest);
                if (path_out) snprintf(path_out, path_cap, "%s", p);
                if (size_out) *size_out = (long)sb.st_size;
                got = true;
            }
        }
    }
    FSUNLOCK();
    return got;
}

void spectrogram_offload_done(uint32_t idx)
{
    FSLOCK();
    if (idx == s_seg_pinned) {
        char p[80];
        seg_path(p, sizeof(p), idx);
        // #REC-12 (sweep-A): сегмент читает HTTP-слой — удаление откладываем тем же путём,
        // что и неудачный unlink (зомби, удалится на следующем claim/кольцом).
        bool removed = false;
        if (pin_unlink_begin(idx)) {
            /* Release FS lock around quiet wait + unlink — can take seconds. */
            FSUNLOCK();
            removed = quiet_unlink_path(p);
            FSLOCK();
            pin_unlink_end(idx);
        }
        s_seg_pinned = 0xFFFFFFFFu; /* always unpin — file already on server */
        if (removed) {
            LOCK();
            if (s_status.seg_count) s_status.seg_count--;
            s_status.flash_full = false;
            reg_remove(idx);                     // #FW-60
            UNLOCK();
            if (s_seg_zombie == idx) s_seg_zombie = 0xFFFFFFFFu;
            ESP_LOGI(TAG, "offload_done: seg_%05" PRIu32 " removed from flash", idx);
        } else {
            s_seg_zombie = idx;
            ESP_LOGW(TAG, "offload_done: unlink deferred, pin released, zombie=%" PRIu32, idx);
        }
    }
    FSUNLOCK();
}

void spectrogram_offload_release(uint32_t idx)
{
    FSLOCK();
    if (idx == s_seg_pinned) s_seg_pinned = 0xFFFFFFFFu;  // файл оставляем для повтора
    FSUNLOCK();
}

// #REC-11 pull: удалить завершённый сегмент по индексу (PC-клиент подтвердил приём
// через POST /api/waterfall/segment/delete). В отличие от offload_done (снимает pin
// именно push-выгрузки), работает для любого завершённого сегмента, выбранного ПК.
// НИКОГДА не трогает СЕЙЧАС открытый сегмент и pin активной push-выгрузки. Так
// pull-модель освобождает Flash без входящих портов на ПК (ПК сам инициирует связь).
// Возвращает true, если файл удалён.
bool spectrogram_seg_delete(uint32_t idx)
{
    bool ok = false;
    FSLOCK();
    bool is_open   = (s_seg_fp && idx == s_seg_cur);
    bool is_pinned = (idx == s_seg_pinned);
    // #REC-12 (sweep-A): pin_unlink_begin отказывает, если сегмент читает HTTP-слой.
    if (!is_open && !is_pinned && pin_unlink_begin(idx)) {
        char p[80];
        seg_path(p, sizeof(p), idx);
        struct stat sb;
        if (stat(p, &sb) == 0) {
            FSUNLOCK();
            bool removed = quiet_unlink_path(p);
            FSLOCK();
            if (removed && stat(p, &sb) != 0) {
                LOCK();
                if (s_status.seg_count) s_status.seg_count--;
                s_status.flash_full = false;
                reg_remove(idx);                 // #FW-60
                UNLOCK();
                ok = true;
                if (s_seg_zombie == idx) s_seg_zombie = 0xFFFFFFFFu;
                ESP_LOGI(TAG, "seg_delete: seg_%05" PRIu32 ".aswf removed (pull-ack)", idx);
            } else {
                ESP_LOGW(TAG, "seg_delete: unlink seg_%05" PRIu32 " failed", idx);
            }
        }
        pin_unlink_end(idx);
    }
    FSUNLOCK();
    return ok;
}

// #HTTP-FS1: httpd однопоточный — синхронное удаление держало ВСЕХ HTTP-клиентов на время
// http_io_gate (~1 с до тихого окна), FSLOCK (закрытие+открытие сегмента, до 5 с) и unlink.
// Замер до фикса: raw-1229/httpfs1-repro-before.csv (4961/4980 мс на смене сегмента).
// 1 — в очереди; 0 — не завершённый сегмент реестра (открытый/неизвестный: прежний синхронный
// not-deletable); -1 — очередь не создана или полна (клиент повторит). Предпроверка по RAM-реестру
// под LOCK (без FSLOCK и flash); окончательная проверка — в spectrogram_seg_delete под FSLOCK.
int spectrogram_seg_delete_async(uint32_t idx)
{
    LOCK();
    int i = reg_find(idx);
    bool fin = (i >= 0 && s_seg_reg[i].finalized);
    wf_del_req_t r = { .idx = idx, .epoch = s_wf_epoch };
    UNLOCK();
    if (!fin) return 0;
    if (!s_del_q || xQueueSend(s_del_q, &r, 0) != pdTRUE) return -1;
    if (s_fs_sig) xSemaphoreGive(s_fs_sig);
    return 1;
}

// v3: дозовый коэффициент µSv/h per cps. Сохраняется в NVS как IEEE-754 bits.
void spectrogram_set_dose_k(float k)
{
    s_dose_k = k;
    s_dose_gen += 2;   // #DOSE-A: чётность поколения не меняется; монитор сбросит кольцо доз
    nvs_handle_t h;
    if (nvs_open(WF_SETTINGS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    uint32_t bits; memcpy(&bits, &k, 4);
    nvs_set_u32(h, "dose_k_bits", bits);
    nvs_commit(h);
    nvs_close(h);
}

float spectrogram_get_dose_k(void)
{
    return s_dose_k;
}
