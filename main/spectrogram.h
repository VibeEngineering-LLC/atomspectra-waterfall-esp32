#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "wf_v7_store.h"
#include "wf_recover.h"
#include "dose_api.h"       // #DOSE-A: spec_dose_t + прототипы живой МД

// Водопад (спектрограмма): каждая строка — дельта накопительного спектра за
// интервал, uint16 на канал. Источник спектра — модуль spectrum (cmd 0x01).

#define WF_CHANNELS           8192            // = SPECTRUM_CHANNELS
#define WF_ROW_BYTES          (WF_CHANNELS * 2)
#define WF_RING_ROWS_DEFAULT  256             // окно в PSRAM (256 * 16 КБ = 4 МБ)
#define WF_INTERVAL_DEFAULT   5               // сек между строками
#define WF_INTERVAL_MIN       5               // нижняя граница (UI: 5 с)
// Верхняя граница 3600 с (1 ч): автономная многосуточная запись на Flash.
// Ёмкость storage ≈ 763 строки → при 10-мин интервале ≈ 5.3 сут, при 1-ч ≈ 31 сут.
#define WF_INTERVAL_MAX       3600            // верхняя граница (UI: до 60 мин)

// #REC-11-A1: запись сегментами /storage/wf/seg_NNNNN.aswf (каждый — валидный .aswf).
// Сегмент = единица отправки (фаза A2/B), единица кольца keep-last и независимый файл
// для склейки в браузере. Открытый сегмент финализируется, когда следующая строка не
// помещается в 1 МБ (WF_SEG_MAX_BYTES), ИЛИ по возрасту max(MAX_AGE, 4 шага). Возраст
// проверяется при поступлении строки: при шаге 600 с в файле около шести строк, при 3600 с — около четырёх.
#define WF_SEG_MAX_ROWS       64              // 64 * 16 КБ = 1 МБ payload на сегмент
#define WF_SEG_MAX_AGE_SEC    3600            // F14: нижняя граница предела возраста; предел = max(3600, 4*interval_sec) с
#define WF_FSYNC_BATCH        4               // #WF-1: batch fsync only when USB analyzer offline; fflush every row; seg_finalize() always fsyncs (durability)
// #FW-63: сброс метаданных открытого сегмента по ВРЕМЕНИ, а не по числу строк.
// Прежнее условие (WF_FSYNC_BATCH строк И только при отключённом USB) в работе не
// срабатывало никогда: прибор подключён всегда. Расчёт на fflush не оправдался —
// размер файла на носителе не обновлялся до финализации, и оборванный сегмент
// читался реконсиляцией как size=0, то есть терялся ЦЕЛИКОМ (лог платы:
// "reconcile DROP seg_00054.aswf: size=0 poff=4104 -> rows=0"). По времени, а не по
// строкам, потому что строка = interval_sec: при 5 с «каждая строка» дала бы fsync
// раз в 5 с. 60 с — верхняя граница частоты; при боевых 180 с это одна строка.
#define WF_FSYNC_MIN_SEC      60              // #FW-63: не чаще одного fsync открытого сегмента в 60 с
#define WF_HDR_RESERVE        4096            // .aswf JSON-заголовок (добивается пробелами)
#define WF_SEG_HEADER         (8 + WF_HDR_RESERVE)  // offset payload в сегменте (= 4104)

// Формат сегмента v5 (ASWF v5) — #DATA-1 целостность данных, #FW-41 temperature:
// • После JSON-шапки (offset 8+hlen) идёт baseline-секция: 8192×uint32 LE (32768 Б) —
//   накопительный спектр на момент старта записи.
// • Payload (строки) начинается с offset 8+hlen+WF_BASELINE_BYTES.
// • Каждая строка = спектр (uint16×8192) + duration (uint16) + timestamp (uint32) +
//   latitude (float32) + longitude (float32) + dose_rate (float32) +
//   temperature (float32, #FW-41 t1 детектора, NaN пока -inf не прочитан) + crc32 (uint32).
//   crc32 (#DATA-1a) = стандартный CRC32 (init 0xFFFFFFFF, рефлексия, финальный XOR,
//   poly 0xEDB88320 — zlib-совместим, тот же #CMD-1) по 16406 предшествующим байтам
//   строки. PC при pull пересчитывает и сверяет → детект тихой порчи строки.
// • Шапка самоописываема: "version":5, "row_fields":[...temperature,crc32], "baseline":{...},
//   "seg_seq":N (#DATA-1b глобальный монотонный номер сегмента, NVS-персист, переживает
//   ребут/clear — PC детектит пропуск сегмента по разрыву seq), "total_at_open":T
//   (#DATA-1c накопительный total прибора на момент открытия сегмента — reconciliation:
//   события_прибор = seg[K+1].total_at_open − seg[K].total_at_open. Сверка ОДНОСТОРОННЯЯ:
//   Σ bins seg[K] ≥ события_прибор ВСЕГДА, т.к. per-channel дельта строки клампится в 0
//   при убыли канала (wf_task d<0→0), а total_counts держит истинный знаковый net.
//   Значит Σbins < события_прибор ⟺ ПОТЕРЯ; Σbins ≥ события_прибор = норма (избыток —
//   benign кламп при перекалибровке/дрейфе прибора, счёты мигрируют между каналами)).
// v1: stride=WF_ROW_BYTES (нет поля row_stride); v2: stride=16386; v3: stride=16402;
// v4: stride=16406; v5 (#FW-41): +temperature float32 перед crc → segment stride=16410,
// stream-export (без crc) stride=16406. Потребители авто-детектят stride и наличие
// поля temperature из row_fields шапки → v1..v4 читаются как прежде (temp=нет).
#define WF_DUR_BYTES          2                              // uint16 LE, секунды
#define WF_TS_BYTES           4                              // uint32 LE, unix timestamp
#define WF_GPS_BYTES          8                              // float32 LE lat + lon (NaN без GPS)
#define WF_DOSE_BYTES         4                              // float32 LE µSv/h (NaN если k=0)
#define WF_TEMP_BYTES         4                              // #FW-41: float32 LE t1 детектора °C (NaN пока -inf не прочитан)
#define WF_CRC_BYTES          4                              // #DATA-1a: uint32 LE CRC32 строки (16406 Б до него)
#define WF_ROW_PRECRC         (WF_ROW_BYTES + WF_DUR_BYTES + WF_TS_BYTES + WF_GPS_BYTES + WF_DOSE_BYTES + WF_TEMP_BYTES)
                                                             // = 16406, байты до CRC (= stride stream-экспорта без crc)
#define WF_ROW_STRIDE         16426   // ASWF v6: + rec_session, row_seq, row_flags, sat_ch, sat_lost (aswf_v6.h)
#define WF_BASELINE_BYTES     (WF_CHANNELS * 4)             // = 32768, baseline секция (uint32 LE)

typedef struct {
    uint64_t write_last_us, write_mean_us, write_max_us;
    uint64_t phase_us[5], phase_max_us[5]; /* rotate, room, open, append, sync */
    uint32_t write_errors, fsync_errors, unclosed_at_start;
    bool     recording;
    bool     persist;        // писать строки во флэш
    bool     flash_full;     // #REC-11-A1: кольцо активно (старые сегменты затираются)
    bool     ready;          // PSRAM выделена
    uint32_t interval_sec;
    uint32_t ring_capacity;  // ёмкость кольца, строк
    uint32_t ring_count;     // валидных строк в кольце
    uint32_t total_rows;     // строк записано с момента start (монотонно)
    uint32_t flash_rows;     // строк во флэш записано за сессию (монотонно)
    uint32_t seg_count;      // #REC-11-A1: завершённых сегментов на Flash сейчас
    // #FW-57 (P-016 «Побочная находка», 2026-08-19): до этого фикса ОДНО поле
    // seg_dropped считало два разных события (реальная потеря в seg_reconcile
    // И безопасное вытеснение кольцом в make_room) — рост счётчика было нельзя
    // интерпретировать однозначно. Теперь разведено на два поля с непересекающимся
    // смыслом:
    uint32_t seg_lost;       // РЕАЛЬНАЯ потеря данных: boot-реконсиляция (seg_reconcile)
                             // нашла сегмент с size=0, хотя строки физически могли быть
                             // записаны на flash (inode не обновился без fsync — см. P-016).
                             // НЕ включает штатное вытеснение кольцом (см. seg_evicted).
                             // Накопительный, переживает ребут (NVS "seg_lost"); сбрасывается
                             // только явной очисткой (spectrogram_clear) — как и seg_evicted,
                             // молча обнулять ребутом нельзя (тот же урок, что и P-015).
    // #FW-56: накопительный счётчик БЕЗОПАСНЫХ вытеснений кольцом keep-last
    // (make_room — сегмент уже был скачан или устарел), переживает ребут (NVS).
    // Зачем отдельно от seg_lost: раньше «сегментов стало меньше, а счётчик 0»
    // читалось как тихая потеря данных — так родился ложный инцидент P-015.
    // Пишется в NVS В МОМЕНТ вытеснения: откладывать до открытия следующего
    // сегмента нельзя — вытеснение идёт по prep-триггеру в середине сегмента,
    // и ребут в этом окне уносил счётчик.
    uint32_t seg_evicted;
    time_t   started_at;
    // #FW-21: длительность ТЕКУЩЕЙ сессии записи по монотонным часам (esp_timer),
    // НЕ зависит от NTP/wall-time. Источник истины для «Время записи» в UI —
    // устойчив к невалидному started_at, ребуту (restore заводит заново) и F5
    // (клиент берёт готовое число с платы, не считает сам). 0 когда не пишем.
    uint32_t elapsed_sec;
    // ASWF v6 (/status): счётчики целостности; все, кроме rec_session, в RAM, Clear обнуляет
    uint32_t rec_session, rows_lost, seg_open_fail, fin_err, sat_rows, sat_lost,
             tail_lost, resync_no_row, seg_evicted_delivered, cleared_segs;
    wf_recover_t recovery;  // first interval after automatic resume
} wf_status_t;

// ASWF v6: поля строки кольца для export (кроме самого спектра).
typedef struct {
    uint16_t dur; float temp; uint32_t ts; uint16_t flags; uint16_t sat_ch; uint32_t sat_lost; float dose;
} wf_row_info_t;

// Колбэк рассылки новой строки (web_server регистрирует для WS-броадкаста).
typedef void (*wf_row_cb_t)(const uint16_t *row, size_t bytes, uint32_t total_index);

void   spectrogram_init(void);
// #REC-11-A1: автономное возобновление после ребута/сбоя питания.
// Сначала сверяет каталог сегментов (/storage/wf): пропатчивает счётчики у
// недописанных файлов, удаляет пустые, восстанавливает s_seg_next/seg_count.
// Если запись была активна с persist — продолжает писать в НОВЫЙ сегмент
// (без mid-segment append — каждый файл остаётся валидным .aswf).
// Вызывать на boot ПОСЛЕ spectrogram_init() (см. main.c).
void   spectrogram_restore(void);
// true, если водопад сейчас в режиме записи (для USB-реконнекта: переслать -sta).
bool   spectrogram_is_recording(void);
void   spectrogram_get_status(wf_status_t *out);
// #FW-23: вызвать из SNTP time-sync callback. Если запись уже идёт и
// started_at был зафиксирован ДО синхронизации часов (near-epoch), пересчитать
// его через монотонный аптайм-якорь — иначе весь .n42-экспорт сегмента застрянет
// на 1970 год. Идемпотентно/безопасно вызывать и когда коррекция не нужна.
void   spectrogram_time_synced(void);

// #FW-55 (P-016): финализировать открытый сегмент перед штатным ребутом/OTA.
// Без вызова теряется всё накопленное в текущем сегменте (до WF_SEG_MAX_ROWS строк).
void   spectrogram_prepare_reboot(void);
// #RST-TAIL (1.2.30): перед отправкой -rst прибору закрыть внеочередную строку водопада (хвост до одного шага записи).
// Блокирует до timeout_ms; true — строка закрыта или хвоста нет, false — таймаут (Сброс выполняется без хвоста).
bool   spectrogram_flush_tail(uint32_t timeout_ms);
int    spectrogram_start(void);
int    spectrogram_stop(void);
/* #FW-65: 0 = seg_* gone and counters match flash; -1 = recording (no
 * side effects); -2 = partial delete (registry / seg_count / s_seg_next
 * rebuilt from leftover; NVS evict/lost left intact). */
int    spectrogram_clear(void);
/* #FW-65: lock-free cancel for wf_offload. Write under FSLOCK in Clear;
 * read from post_segment without taking FSLOCK (deadlock otherwise). */
void   spectrogram_clear_begin_pending(void);
void   spectrogram_clear_end_pending(void);
bool   spectrogram_clear_is_pending(void);
void   spectrogram_set_interval(uint32_t sec);
void   spectrogram_set_persist(bool on);
void   spectrogram_set_row_cb(wf_row_cb_t cb);

// Копирует до max_rows новейших строк кольца в dst (row-major uint16,
// хронологически — старейшая из окна первой). Возвращает число строк;
// *first_total_index = total-индекс первой возвращённой строки.
size_t spectrogram_copy_window(uint16_t *dst, size_t max_rows, uint32_t *first_total_index);

// #FW-5: копирует реальные длительности (сек) до max_rows новейших строк кольца,
// выровненные со spectrogram_copy_window/stream_window (старейшая из окна первой).
// Возвращает число элементов. Элемент 0 = device-время не продвинулось за тик
// (потребитель N42 подставляет номинальный interval_sec при делении на длительность).
size_t spectrogram_copy_window_durations(uint16_t *dst, size_t max_rows);

// #FW-41: температуры детектора (t1, °C) до max_rows новейших строк кольца,
// выровненные с spectrogram_copy_window/stream_window (старейшая из окна первой).
// NaN в элементе = на момент строки прибор ещё не прислал -inf (T неизвестна).
// Возвращает число записанных элементов.
size_t spectrogram_copy_window_temps(float *dst, size_t max_rows);

// Колбэк отдачи одной строки окна (возврат false прерывает стрим).
typedef bool (*wf_emit_cb_t)(void *ctx, const uint16_t *row, size_t bytes);

// Потоковая отдача окна кольца БЕЗ большого буфера: каждая строка копируется
// под локом в bounce (размер WF_ROW_BYTES), затем emit() вызывается ВНЕ лока
// (сетевой I/O не держит мьютекс рекордера). Отдаёт все ring_count строк
// (хронологически), не упираясь в PSRAM. Возвращает число отданных строк;
// *first_total_index = total-индекс первой строки (выставляется до первого emit).
size_t spectrogram_stream_window(uint16_t *bounce, size_t max_rows,
                                 uint32_t *first_total_index,
                                 wf_emit_cb_t emit, void *ctx);

// Каталог сегментов на Flash (/storage/wf). Файлы seg_NNNNN.aswf — каждый
// самостоятельный валидный .aswf. Используется web-слоем для листинга/отдачи.
const char *spectrogram_seg_dir(void);

// Индекс СЕЙЧАС открытого (недописанного) сегмента или 0xFFFFFFFF, если открытого
// нет. Web-слой помечает его finalized:false в /segments (его шапка ещё не
// пропатчена — saved_rows=0; забирать его в браузер не нужно до finalize).
/* spectrogram_seg_open_index() удалена в #FW-61 — см. комментарий на месте определения
   в spectrogram.c. Открытый сегмент определяется по реестру: finalized == false. */

// #REC-11-A2: координация автономной выгрузки с кольцом keep-last.
// claim — застолбить (pin) старейший завершённый сегмент: кольцо его не удалит,
//   пока он выгружается. Возвращает true и заполняет idx/name/path/size, либо
//   false (уже занято другой выгрузкой, либо нечего слать).
// done — вызвать после подтверждённого 2xx: удалить файл с Flash и снять пин.
// release — снять пин без удаления (выгрузка не удалась, файл оставить для повтора).
bool spectrogram_offload_claim(uint32_t *idx_out, char *name_out, size_t name_cap,
                               char *path_out, size_t path_cap, long *size_out);
bool spectrogram_offload_pin_held(uint32_t idx);   // F07: false — Clear снял пин, файл удалён
void spectrogram_offload_done(uint32_t idx);
void spectrogram_offload_release(uint32_t idx);

// #REC-11 pull: удалить завершённый сегмент по индексу (PC подтвердил приём через
// POST /api/waterfall/segment/delete). Не трогает открытый/pinned сегмент. true=удалён.
bool spectrogram_seg_delete(uint32_t idx);
// #HTTP-FS1: то же в задаче wf_fs_task (не блокирует httpd).
// 1 = в очереди; 0 = не завершённый сегмент реестра (not-deletable); -1 = очередь полна/нет.
int spectrogram_seg_delete_async(uint32_t idx);

// #FW-60: снимок RAM-реестра сегментов для листинга /api/waterfall/segments.
// Все поля известны в момент создания сегмента, поэтому листинг не трогает flash вовсе
// (раньше — opendir/stat/fopen на каждый запрос: max 1550 мс при четырёх файлах).
// Порядок — по возрастанию idx. Возвращает число заполненных записей (≤ cap).
// Ёмкость реестра. Частая запись даёт МАЛО крупных файлов (закрытие по размеру 1 МБ), редкая —
// МНОГО мелких (закрытие по возрасту max(WF_SEG_MAX_AGE_SEC, 4 шага), смене параметров,
// перезапуску). При редком шаге первым может кончиться реестр, а не место: при шаге 3600 с
// 256 файлов по четыре строки ≈ 42 суток, при 600 с (по шесть строк) ≈ 10,7 суток. Полный реестр (F13) —
// обычное вытеснение старейшего завершённого сегмента (make_room), запись не останавливается.
//
// 256 — степень двойки. Цена: запись 32 Б
// (26 Б полей + выравнивание до кратного 8 из-за int64_t), итого 256×32 = 8 КБ; с #FW-19
// (поля g0/g1) — 40 Б и 256×40 = 10 КБ — столько же
// временно берётся в куче на время формирования листинга. Держать эту цифру в соответствии
// с составом структуры: добавление поля молча увеличивает и реестр, и буфер обработчика.
// Не считать «по максимальному размеру сегмента»: первая редакция так получила 24 —
// в девять раз меньше факта, реестр молча терял бы большую часть листинга.
// Не забывать вычесть резерв и учесть блочность: без них выходит 254 (завышение на 16 %).
// 1.2.45: + поля записи (session, first_seq, t_first, t_last, step) — 64 Б; + rid_ok, record_id[16] — 80 Б, 256×80 = 20 КБ; реестр — в PSRAM.
#define WF_SEG_REG_MAX 256
typedef struct {
    int64_t  started_at;
    uint32_t idx;
    uint32_t seg_seq;
    uint32_t rows;
    // #FW-61: ФАКТИЧЕСКИЙ размер файла (stat), а не вычисленный обратной формулой.
    // Формула `rows*WF_ROW_STRIDE + WF_SEG_HEADER + WF_BASELINE_BYTES` верна только для
    // текущего формата v5: на flash легитимно живут сегменты v1..v4, пережившие OTA, у
    // них другой stride и нет baseline-секции. Для v2-файла из 64 строк формула завышает
    // размер на 34 304 Б, и приёмник (сверяет длину скачанного с заявленной) отвергает
    // сегмент КАЖДЫЙ проход, никогда не подтверждает — файл висит, пока кольцо не сотрёт.
    uint32_t bytes;
    // #FW-19 (sweep-A): полуинтервал [g0,g1) глобальных индексов строк ТЕКУЩЕЙ сессии
    // записи, попавших в этот сегмент. g0==g1 — сегмент не из текущей сессии (прежняя
    // сессия, до ребута) или диапазон неизвестен. Нужен экспорту n42 полной истории,
    // чтобы не выдать строку дважды (flash + кольцо).
    uint32_t g0;
    uint32_t g1;
    bool     finalized;
    bool     valid;
    uint8_t  format;     //7 ASW7, 8 ASW8; older segments retain their original format
    uint8_t  clean;      // ASWF v6: WF6_CLEAN_* (0 null, 1 true, 2 false)
    uint8_t  fin_err;    // маска ошибок финализации (имеет смысл при clean != null)
    uint8_t  rid_ok;     // 1.2.45: record_id прочитан из шапки ASWF 7 (иначе в списке null)
    // 1.2.45: запись (wf_seg_info.h): сессия и seq первой строки, конец первой и последней строки (unix с), шаг (с)
    uint32_t session, first_seq, t_first, t_last, step;
    uint8_t  record_id[16];   // 1.2.45: случайный id сегмента из шапки (wf_seg_rid.h)

} wf_seg_reg_t;
int spectrogram_seg_registry_snapshot(wf_seg_reg_t *out, int cap);

// #FW-19 (sweep-A): атомарный (под одним локом) снимок для экспорта n42 полной истории:
// реестр по возрастанию idx (возврат — число записей), длительности строк окна кольца
// (старейшая первой, элемент i — строка total_rows-ring_count+i), статус, эпоха кольца.
int  spectrogram_export_snapshot(wf_seg_reg_t *reg, int reg_cap, uint16_t *durs,
                                 size_t dur_cap, wf_status_t *st, uint32_t *epoch);
// Копия строки кольца с глобальным индексом g (WF_ROW_BYTES). false — строка уже
// вытеснена из RAM или кольцо сброшено (start/clear сменили эпоху).
bool spectrogram_copy_ring_row(uint32_t g, uint32_t epoch, uint16_t *dst);
bool spectrogram_copy_ring_row_ex(uint32_t g, uint32_t epoch, uint16_t *dst, wf_row_info_t *info);
// #REC-12 (sweep-A): пин сегмента на время чтения HTTP-слоем (GET /segment, экспорт).
// false — сегмент прямо сейчас удаляется (или слот чтения занят).
bool spectrogram_seg_pin_read(uint32_t idx);
void spectrogram_seg_unpin_read(uint32_t idx);

// v3: дозовый коэффициент µSv/h per cps. 0.0 → NaN в dose_rate строк.
// Сохраняется в NVS, переживает ребут.
void  spectrogram_set_dose_k(float k);
float spectrogram_get_dose_k(void);

// channel,k_factor or dosecurve-v1. A valid energy file can wait for calibration.
// All optional string outputs refer to immutable literals.
bool spectrogram_validate_dose_curve(const char *path,int *n,const char **format);
bool spectrogram_load_dose_curve(void);
uint32_t spectrogram_dose_curve_status(int *n,const char **format,const char **state);
int   spectrogram_get_dose_curve_n(void); // число точек (0 = кривая не загружена)
// v3: вычислить мощность дозы строки (LUT если загружена, иначе scalar k, иначе NaN).
float spectrogram_compute_dose_rate(const uint16_t *bins, uint32_t dur);
