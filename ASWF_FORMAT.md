# Формат файла ASWF — спецификация для интеграции

[🇬🇧 English](ASWF_FORMAT.en.md) · [← README](README.md) · [Водопад](WATERFALL.md)

**ASWF** (AtomSpectra Waterfall Format) — бинарный формат хранения спектрограммы
(водопада): хронологическая последовательность спектров, снятых через фиксированные
интервалы. Каждый файл `.aswf` самодостаточен — содержит полный заголовок и данные,
не требует внешней схемы.

---

## История версий

| Версия | Ключевые изменения |
|--------|-------------------|
| **v1** | Базовый формат. 16384 байт/строка (8192 × uint16 LE). Нет поля длительности. |
| **v2** | +2 байта uint16 LE длительности в конце каждой строки. `row_stride=16386`, `row_time` в заголовке. |
| **v3** | Self-describing `row_fields`. Поля метки времени, GPS, мощности дозы. Секция baseline. Флаг сжатия. `row_stride=16402`. |
| **v4** | +per-row `crc32` (контроль целостности строки, `covers=16402`). `row_stride=16406`. В заголовок добавлены `seg_seq` и `total_at_open` (детект пропуска сегментов и reconciliation). |
| **v5** | +`temperature` (float32, °C детектора) перед `crc32` → `crc32.offset/covers` сдвинулись на `16406`. `row_stride=16410` (`firmware-v1.0.11`, #FW-41). |
| — | `firmware-v1.2.15` (#FW-62, geometry unchanged): в заголовок добавлены `temp_at_open` и `calib_changed` — не новая версия формата, `row_stride` не менялся, только два необязательных поля JSON-шапки. |
| **v6** | +`rec_session`, `row_seq`, `row_flags`, `sat_ch`, `sat_lost` → `row_stride=16426`, `crc32` покрывает 16422 Б. Контрольные суммы шапки и baseline. Трейлер 64 Б в конце файла. `timestamp` — конец интервала. См. раздел «ASWF v6». |

---

## ASWF v6

Разделы после этого описывают v1–v5; всё, что отличается в v6, — здесь. Все числа little-endian.

### Структура файла

```
"ASWF" | hlen u32 (4096) | JSON-шапка | baseline 32768 Б (только segment/stitched) | строки по 16426 Б | трейлер 64 Б
```

`P = 8 + hlen + B` (B = 32768 или 0). `R = (size − P) // 16426`, остаток `rem = (size − P) % 16426`.
Трейлер есть у финализированного сегмента и у export. Старые читатели отбрасывают его как неполную строку.

### Строка (stride 16426)

| Поле | Тип | Смещение | Смысл |
|---|---|---|---|
| spectrum | uint16[8192] | 0 | отсчёты за интервал, срез на 65535 |
| duration | uint16 | 16384 | длительность по времени прибора, с |
| timestamp | uint32 | 16386 | unix-время **конца** интервала; 0 при бите 6 |
| latitude, longitude | float32 | 16390, 16394 | NaN — нет данных |
| dose_rate | float32 | 16398 | мкЗв/ч, NaN — нет |
| temperature | float32 | 16402 | °C детектора, NaN — нет |
| rec_session | uint32 | 16406 | сессия записи (новая при Start, Clear, восстановлении после перезагрузки) |
| row_seq | uint32 | 16410 | номер строки в сессии с 0 |
| row_flags | uint16 | 16414 | биты ниже |
| sat_ch | uint16 | 16416 | число каналов, где прирост превысил 65535 |
| sat_lost | uint32 | 16418 | сумма срезанного (с насыщением) |
| crc32 | uint32 | 16422 | zlib CRC32 байтов `[0, 16422)` строки |

| Бит `row_flags` | Имя | Смысл |
|---|---|---|
| 0 | SAT | `sat_ch > 0` |
| 1 | ZERO_AFTER_RESET | резерв: нулевую строку после Сброса плата не пишет |
| 2 | RESYNC_BEFORE | перед строкой пересинхронизация опоры без строки: отсчёты потеряны |
| 3 | DEV_TIME_BACK | время прибора откатилось, `duration = 0` |
| 4 | GAP_BEFORE | перед строкой разрыв `row_seq`; причина — биты 8–13 |
| 5 | SESSION_FIRST | первая строка сессии, записанная на Flash (в export не ставится) |
| 6 | CLOCK_UNSYNCED | часы платы не синхронизированы, `timestamp = 0` |
| 7 | REBOOT_BEFORE | сессию начало восстановление после перезагрузки (вместе с битом 5) |
| 8 | GAP_RING | переполнение кольца ОЗУ |
| 9 | GAP_OPEN_FAIL | сегмент не открылся |
| 10 | GAP_WRITE_FAIL | сбой записи строки |
| 11 | GAP_PERSIST | запись на Flash выключалась |
| 12 | GAP_TAIL_LOST | потерян хвост перед Сбросом прибора |
| 13 | GAP_SHUTDOWN | недописанные строки при штатной перезагрузке (в `gap_causes` шапки) |
| 15 | DEVICE_RESET | прибор обнулил накопление: строка считается от нуля |

Содержимое строки для сравнения дублей — байты `[0, 16414)` и `[16416, 16422)` (без `row_flags` и `crc32`).

### Шапка

Ключи v5 без изменений (`version` = 6; `total_at_open` только у сегмента; `saved_rows` и `saved_at` всегда 0).
`row_fields` — 13 дескрипторов, у `timestamp` есть `"meaning":"row_end"`. `version` и `row_stride` лежат в первых 319 Б JSON.
Новые ключи — в конце JSON в этом порядке:

| Ключ | У кого | Значение |
|---|---|---|
| kind | все | `"segment"`, `"export"`, `"stitched"` (пишет приёмник) |
| rec_session | segment, export | = полю каждой строки |
| row_seq_first | segment | `row_seq` первой строки |
| prev_rec_session | первый сегмент сессии | сессия предыдущего сегмента |
| prev_seg_seq | segment | последний закоммиченный сегмент |
| prev_fin_err | segment | маска итога финализации `prev_seg_seq`: 0 fflush, 1 fsync, 2 fclose, 3 размер, 4 запись строки, 5 fsync строки, 6 не финализирован. Нет ключа — неизвестно |
| gap_causes | segment | биты 8–13 как в `row_flags`; бит 14 — был Clear |
| rows_lost_before | segment | потерянные строки сессии с последней записанной |
| prev_session_rows_lost | первый сегмент сессии | строки прошлой сессии, не дописанные при Start или штатной перезагрузке; только если её последний сегмент финализирован успешно |
| cleared_seq_min, cleared_seq_max | при бите 14 | диапазон `seg_seq`, стёртых Clear |
| sat_policy | все | `"clip"` |
| baseline_crc32 | segment | CRC32 байтов `[8+hlen, P)` |
| hdr_crc32 | все | **последний ключ**; CRC32 байтов файла `[0, 8 + pos)`, где `pos` — позиция `,"hdr_crc32":` в JSON |

`hdr_crc32` проверяется при наличии ключа независимо от `version` и обязателен, если в `row_fields` есть `row_seq`.

Шапка `kind="stitched"`: без `rec_session`, `row_seq_first`, `prev_*`, `gap_causes`, `rows_lost_before`, `cleared_seq_*`, `seg_seq`, `total_at_open`, `baseline_crc32`; `hdr_crc32` пересчитан; baseline — первого сегмента.

### Трейлер (64 Б)

| Смещение | Поле | Смысл |
|---|---|---|
| 0 | magic | `"ASWT"` |
| 4, 6 | trailer_ver u16, trailer_len u16 | 1, 64 |
| 8 | rows | число строк |
| 12, 16 | row_seq_first, row_seq_last | |
| 20 | seg_seq | у export 0 |
| 24 | rec_session | |
| 28 | hdr_crc32 | = шапке |
| 36, 40 | sat_rows, sat_lost_total | |
| 44 | rows_lost_in | export: строки, вытесненные из кольца во время выдачи; segment: 0 |
| 48 | seg_flags | бит 0 — сегмент закрыт из-за смены интервала или калибровки |
| 52 | saved_at | unix-время или 0 |
| 60 | trailer_crc32 | CRC32 байтов 0..59 |

Байты 32–35 и 56–59 — резерв, 0. Все поля — uint32, кроме отмеченных.

### Правила читателя

1. Проверить `"ASWF"`, разобрать первый полный JSON-объект, проверить `hdr_crc32`; у сегмента — `baseline_crc32`.
2. Трейлер верен, если одновременно: `rem == 64`, магия, `trailer_crc32`, `rows == R`, `rec_session`/`seg_seq`/`hdr_crc32` равны шапке, `row_seq_last` = последней строке. Иначе сегмент неподтверждён, хвост отбрасывается; строки проверяются своими CRC.
3. В сегменте `row_seq` строки 0 равен `row_seq_first`, дальше строго +1 (по модулю 2^32); бит 4 — только у строки 0. В export бит 4 возможен у любой строки.
4. Сегмент подтверждён, если трейлер верен и в `prev_fin_err` следующего нет битов 0, 1, 3. Бит 6 при верном трейлере — обрыв после fsync, данные целы.
5. Ключ строки — (`rec_session`, `row_seq`). Тот же ключ с тем же содержимым — дубль; с другим — конфликт, сохранить и сообщить. Потери считаются по этому ключу, не по времени. Первая полученная строка с `row_seq = k > 0` без бита 5 означает: k строк сессии не получены.
6. Начало строки = `timestamp − duration`; база времени — первая строка со снятым битом 6, а не `started_at`. Невозрастающий `timestamp` — «часы переставлены», не дефект. В сегментах v3–v5 `timestamp` — время записи на Flash, в export v5 — расчётное начало строки.
7. Файл с `kind="segment"` без верного трейлера, в котором `R > 64`, меняется `rec_session`, рвётся `row_seq` или у строки `i > 0` стоят биты 4, 5, 7, — склеен старым приёмником: это стыки, а не дефект платы.

### Baseline

Baseline меняется только при Start, при восстановлении после перезагрузки и на первом снимке после него (до первой строки). Внутри одной `rec_session` он одинаков во всех сегментах; между сессиями — разный.
Абсолютный спектр на строке `i` = baseline сессии + сумма строк сессии до `i` включительно — только до первой строки с битом 15, 2 или 12. После бита 15 абсолютный спектр = сумма строк начиная с неё; после бита 2 сумма занижена на неизвестную величину. Срезанное (`sat_lost`) по каналам не восстанавливается.

### Как распознать события

| Событие | Признаки |
|---|---|
| Обрыв питания | у открытого сегмента нет трейлера; следующий — новая сессия, биты 5 и 7, нет `prev_fin_err` и `prev_session_rows_lost` |
| Штатная перезагрузка | `prev_fin_err = 0`, `prev_session_rows_lost = n`, в `gap_causes` бит 13 при n > 0 |
| Clear | `gap_causes` бит 14, `cleared_seq_min..max` |
| Стоп/Старт | новая сессия, бит 5 |
| Сброс прибора | бит 15 |
| Сегмент пропал | на него ссылается `prev_seg_seq`, а файла нет |

### Склейка и `.segments.jsonl`

Склейка: шапка `stitched`, baseline первого сегмента, затем только строки (без трейлеров). Разные `row_stride` или калибровки — разные файлы. Рядом `<имя>.segments.jsonl`, по строке JSON на сегмент: `seg_seq`, `name`, `rec_session`, `file_row_index`, `rows`, `hdr`, `hdr_crc_ok`, `trailer` (hex или null), `confirmed`, `sha256`, `baseline_crc32`; для первого сегмента каждой сессии — `baseline_b64` или путь к файлу baseline.

---

## Структура файла

### v1 / v2

```
Offset 0:      4 bytes   Магия "ASWF" (ASCII)
Offset 4:      4 bytes   uint32 LE: hlen (зарезервированный размер JSON-области)
Offset 8:      hlen bytes JSON-заголовок (UTF-8, дополнен пробелами до hlen)
Offset 8+hlen: N × stride строк данных (старейшая первая)
```

### v3

```
Offset 0:          4 bytes     Магия "ASWF" (ASCII)
Offset 4:          4 bytes     uint32 LE: hlen
Offset 8:          hlen bytes  JSON-заголовок (UTF-8, дополнен пробелами до hlen)
Offset 8+hlen:     B bytes     Baseline-спектр (если "baseline" есть в заголовке; иначе 0)
Offset 8+hlen+B:   N × stride  Строки данных (старейшая первая)
```

где `B = baseline.channels × 4` (uint32 на канал; в ранних файлах ключ назывался `count`),
либо `0` если секция отсутствует.

> **Важно:** `hlen` — зарезервированный размер, не фактическая длина JSON-текста.
> Текущее значение всегда `4096`. Смещение payload = `8 + hlen + B`.
> Парсер обязан использовать `hlen` и `B`, а не сканировать `}`.

---

## JSON-заголовок

Заголовок полностью самоописываем — все поля, нужные для декодирования, внутри файла.

### Поля (все версии)

| Ключ           | Тип              | Обязательный | Описание |
|----------------|------------------|:---:|------|
| `format`       | string           | да  | Всегда `"atomspectra-waterfall"` |
| `version`      | int              | да  | `1`…`5` (текущая прошивка пишет `5`) |
| `channels`     | int              | да  | Каналов в строке; текущее значение `8192` |
| `dtype`        | string           | да  | Тип элемента спектра: `"uint16"` |
| `byte_order`   | string           | да  | Порядок байт: `"little"` |
| `interval_sec` | int              | да  | Номинальный интервал записи, секунды |
| `started_at`   | int (unix ts)    | да  | Метка времени первой строки (UTC, с от эпохи); `0` = NTP не синхронизирован |
| `saved_rows`   | int              | да  | Число строк в файле; `0` у открытого/незакрытого файла |
| `saved_at`     | int (unix ts)    | да  | Время финализации; `0` у открытого файла |
| `serial`       | string           | нет | Серийный номер устройства |
| `calibration`  | array of floats  | нет | Коэффициенты энергетической калибровки. Пишется, только если калибровка задана: с 1.2.28 (R7) нулевой полином (все коэффициенты 0) и NaN/Inf трактуются как «не задана» — поле не пишется. В файлах прежних версий массив из одних нулей = «не задана» |

### Дополнительные поля v2

| Ключ         | Тип   | Описание |
|--------------|-------|----------|
| `row_stride` | int   | Размер строки в байтах (`16386`). Отсутствует в v1 |
| `row_time`   | object | `{"dtype":"uint16","unit":"sec","offset":16384}` |

### Дополнительные поля v3

| Ключ          | Тип    | Описание |
|---------------|--------|----------|
| `row_fields`  | array  | Описание полей каждой строки (см. ниже) |
| `row_stride`  | int    | Суммарный размер строки в байтах (вычисляется из `row_fields`) |
| `compressed`  | bool   | `true` = строки сжаты RLE (по умолчанию `false`) |
| `baseline`    | object | Описание baseline-секции между заголовком и payload (см. ниже) |

### Объект `row_fields` (v3)

Массив дескрипторов полей строки. Парсер читает только описанные поля; неизвестные — игнорирует.

```json
"row_fields": [
  {"name": "spectrum",         "dtype": "uint16",  "channels": 8192, "offset": 0},
  {"name": "duration",         "dtype": "uint16",                    "offset": 16384},
  {"name": "timestamp",        "dtype": "uint32",                 "offset": 16386},
  {"name": "latitude",         "dtype": "float32",                "offset": 16390},
  {"name": "longitude",        "dtype": "float32",                "offset": 16394},
  {"name": "dose_rate_usv_h",  "dtype": "float32",                "offset": 16398}
]
```

| Поле               | Тип     | Описание |
|--------------------|---------|----------|
| `spectrum`         | uint16  | Спектр: `channels` каналов, LE, импульсы за интервал |
| `duration`         | uint16  | Фактическая длительность среза, секунды (0 = использовать `interval_sec`) |
| `timestamp`        | uint32  | Unix-метка начала строки (UTC, с); 0 = неизвестно |
| `latitude`         | float32 | Широта в десятичных градусах; NaN = нет данных |
| `longitude`        | float32 | Долгота в десятичных градусах; NaN = нет данных |
| `dose_rate_usv_h`  | float32 | Мощность дозы, мкЗв/ч; NaN = нет данных |

Поля `latitude`, `longitude`, `dose_rate_usv_h`, `timestamp` — опциональны.
Если устройство не имеет GPS или дозиметра — соответствующие дескрипторы отсутствуют в `row_fields`.

### Объект `baseline` (v3+)

```json
"baseline": {
  "dtype":      "uint32",
  "channels":   8192,
  "byte_order": "little"
}
```

Baseline — накопленный спектр устройства на момент **начала** текущей сессии записи.
Физически: `channels` × uint32 LE = 32768 байт, расположены между JSON-областью и payload
(размер `B = baseline.channels × 4`).

> **Именование:** текущая прошивка пишет ключ `channels`; в ранних примерах встречается
> `count` — парсер должен принимать оба (`baseline.channels ?? baseline.count`). Поля
> `offset` в объекте нет — смещение всегда `8 + hlen`.

Полезен для абсолютной реконструкции спектра (baseline + сумма строк водопада = полный накопленный спектр).

### Дополнительные поля v4 / v5

**v4** добавляет per-row контроль целостности; **v5** — температуру детектора.

| Поле row_fields | Введён | Тип | Offset (v5) | Описание |
|---|---|---|---|---|
| `temperature` | v5 | float32 | 16402 | Температура детектора, °C; `NaN` (`0x7FC00000`) пока прибор не отдал `-inf` |
| `crc32`       | v4 | uint32  | 16406 | CRC32 строки; `covers` = число покрытых байт от начала строки |

В v4 `crc32` был на offset `16402` (сразу за `dose_rate`), `covers=16402`. В v5 перед ним
вставлена `temperature`, поэтому `crc32.offset = covers = 16406`. **Парсер обязан брать
`offset`/`covers` из `row_fields`, а не хардкодить** — иначе смена версии ломает разбор.

### Заголовочные поля v4+ (контроль целостности)

| Ключ | Тип | Описание |
|---|---|---|
| `seg_seq`       | int (uint32) | Глобальный монотонный номер сегмента (переживает reboot/clear через NVS). Разрыв последовательности склеенных сегментов = сегмент потерян, кольцо стёрло его до выгрузки (#DATA-1b) |
| `total_at_open` | int (uint32) | Накопленный счётчик прибора на момент открытия сегмента. Дельта между соседними сегментами сверяется с Σ отсчётов предыдущего (reconciliation, #DATA-1c) |

### Заголовочные поля `firmware-v1.2.15+` (термокомпенсация)

| Ключ | Тип | Обязательный | Описание |
|---|---|:---:|---|
| `temp_at_open`  | float (°C)  | нет | Температура детектора (`t1`) на момент открытия сегмента. Источник тот же, что у поля `temperature` в строках (#FW-41) — служебный пакет прибора. Поле отсутствует, если сегмент открылся до прихода первого такого пакета после старта/reboot прошивки: вместо ложного `0` поле просто не пишется. |
| `calib_changed` | bool        | нет | `true`, если `calibration` этого сегмента отличается от `calibration` предыдущего сегмента той же сессии записи. Сравниваются сами коэффициенты, а не факт прихода служебного пакета (он приходит раз в ~30 мин и обычно несёт те же значения). Поле не пишется, если разница отсутствует или сравнивать не с чем (первый сегмент сессии). |

Причина введения: до `#FW-62` калибровка снималась только при старте записи, поэтому все сегменты
длинной сессии несли калибровку первой секунды — термокомпенсация прибора двигает коэффициенты по
ходу прогрева, а в шапку это не попадало (файл описывал сам себя неверно). Теперь калибровка и
температура освежаются при открытии **каждого** сегмента.

### CRC32 строки (v4+)

Стандартный CRC32: init `0xFFFFFFFF`, полином `0xEDB88320` (reflected), финальный XOR
`0xFFFFFFFF` — zlib-совместимый. Поле `crc32` покрывает первые `covers` байт строки
(всё до самого поля). Проверка:

```python
import zlib
def row_crc_ok(row_bytes, covers, stored_crc):
    return (zlib.crc32(row_bytes[:covers]) & 0xFFFFFFFF) == stored_crc
```

Несовпадение = порча строки при передаче/хранении. `covers` берётся из дескриптора
`crc32` в `row_fields` (v4 → 16402, v5 → 16406).

### Пример заголовка v5

```json
{
  "format":       "atomspectra-waterfall",
  "version":      5,
  "channels":     8192,
  "dtype":        "uint16",
  "byte_order":   "little",
  "row_stride":   16410,
  "row_fields": [
    {"name": "spectrum",    "dtype": "uint16",  "channels": 8192,                  "offset": 0},
    {"name": "duration",    "dtype": "uint16",  "unit": "sec",                     "offset": 16384},
    {"name": "timestamp",   "dtype": "uint32",  "unit": "unix_sec",                "offset": 16386},
    {"name": "latitude",    "dtype": "float32", "unit": "deg",                     "offset": 16390},
    {"name": "longitude",   "dtype": "float32", "unit": "deg",                     "offset": 16394},
    {"name": "dose_rate",   "dtype": "float32", "unit": "usv_h",                   "offset": 16398},
    {"name": "temperature", "dtype": "float32", "unit": "celsius",                 "offset": 16402},
    {"name": "crc32",       "dtype": "uint32",  "algo": "crc32", "covers": 16406,  "offset": 16406}
  ],
  "baseline":      {"dtype": "uint32", "channels": 8192, "byte_order": "little"},
  "compressed":    false,
  "seg_seq":       42,
  "total_at_open": 1234567,
  "interval_sec":  60,
  "started_at":    1783157403,
  "saved_rows":    660,
  "saved_at":      1783197003,
  "serial":        "AS-001",
  "calibration":   [0.0, 0.298, 0.0],
  "temp_at_open":  27.5,
  "calib_changed": true
}
```

---

## Данные спектра

Каждый канал строки — **дельта** накопительного спектра: число импульсов за данный интервал. Тип `uint16` — значения `0–65535`.

### Абсолютный спектр (сумма за всё время)

```python
absolute = [0] * channels
for row in rows:
    for ch in range(channels):
        absolute[ch] += row[ch]
```

При наличии baseline (v3): полный накопленный спектр = `baseline[ch] + absolute[ch]`.

### Скорость счёта (отсчётов/с) для строки i

```python
dur_i = duration[i] if duration[i] > 0 else interval_sec
rate  = [row[i][ch] / dur_i for ch in range(channels)]
```

---

## Временны́е метки строк

### v1 / v2 — реконструкция через `started_at`

```
t[0] = started_at
t[i] = started_at + sum(duration[0..i-1])
```

Для строки `j` с `duration[j] == 0` подставить `interval_sec`.
При `started_at == 0` (NTP не синхронизирован) временна́я шкала относительна.

### v3 — прямое поле `timestamp`

Если поле `timestamp` присутствует в `row_fields`, метка времени читается прямо из строки (uint32, UTC, секунды). `0` = неизвестно.
Поле `timestamp` имеет приоритет над реконструированным значением.

Смысл значения зависит от версии: в сегментах v3–v5 это время записи строки на Flash (не раньше конца интервала), в export v5 — расчётное начало строки, в v6 — конец интервала (`"meaning":"row_end"`).

---

## Сжатие (v3, `compressed: true`)

При `compressed: true` область спектра каждой строки хранится в **RLE-кодировке**.
Поля вне спектра (`duration`, `timestamp`, GPS, `dose_rate`) — всегда без сжатия,
после спектрового потока.

### Формат RLE-потока

Поток состоит из uint16 LE элементов:
- Значение `< 0x8000` → **literal**: один канал со значением `v`
- Значение `0x8000..0xFFFE` → **run**: `v & 0x7FFF` последовательных нулей
- Значение `0xFFFF` → зарезервировано

Поток заканчивается когда декодировано ровно `channels` каналов.

> **Ограничение:** max значение в одном канале = 32767 (`0x7FFF`). Для каналов с
> большим числом отсчётов сжатие неприменимо — такие файлы должны иметь `compressed: false`.

**Сжатие нарушает произвольный доступ к строкам** — чтение возможно только
последовательно с начала payload. Для `compressed: false` (дефолт) random-access работает.

При `compressed: true` поле `row_stride` **отсутствует** (переменная длина строк);
число строк определяется декодированием, а не по размеру файла.

---

## Определение версии и смещений

```python
import json, struct, math
from pathlib import Path

def open_aswf(path):
    buf  = Path(path).read_bytes()
    assert buf[:4] == b"ASWF", f"Not ASWF: {buf[:4]!r}"
    hlen = struct.unpack_from("<I", buf, 4)[0]
    hdr  = json.loads(buf[8:8 + hlen].decode("utf-8"))
    ver  = hdr.get("version", 1)

    # Смещение baseline
    baseline_bytes = 0
    if "baseline" in hdr:
        bl = hdr["baseline"]
        baseline_bytes = (bl.get("channels") or bl.get("count") or 0) * 4

    payload_off = 8 + hlen + baseline_bytes

    # Stride и число строк
    if ver == 1:
        stride = hdr["channels"] * 2           # 16384
        compressed = False
    elif ver == 2:
        stride = hdr.get("row_stride", hdr["channels"] * 2)
        compressed = False
    else:  # v3 / v4 / v5 — stride и смещения полей всегда из шапки (row_stride/row_fields)
        compressed = hdr.get("compressed", False)
        stride = hdr.get("row_stride", 0) if not compressed else 0

    n_rows = hdr.get("saved_rows") or (
        (len(buf) - payload_off) // stride if stride else None
    )
    return hdr, buf, payload_off, stride, n_rows, compressed
```

---

## Python: полный парсер (v1–v5)

```python
import json, struct, math
from pathlib import Path

NAN = float("nan")

def read_aswf(path):
    """Читает .aswf (v1–v5), возвращает (header, rows).

    rows — list of dict с ключами из row_fields:
      'spectrum'    : tuple of int
      'duration'    : int (секунды; 0 = подставь interval_sec)
      'timestamp'   : int (unix ts; 0 = неизвестно)   [v3+]
      'latitude'    : float (NaN = нет данных)        [v3+]
      'longitude'   : float (NaN = нет данных)        [v3+]
      'dose_rate'   : float (NaN = нет данных)        [v3+]
      'temperature' : float (NaN = нет данных, °C)    [v5+]
      'crc32'       : int (CRC32 строки, см. covers)  [v4+]
    """
    buf  = Path(path).read_bytes()
    assert buf[:4] == b"ASWF", f"Not ASWF: {buf[:4]!r}"

    hlen = struct.unpack_from("<I", buf, 4)[0]
    hdr  = json.loads(buf[8:8 + hlen].decode("utf-8"))
    ver  = hdr.get("version", 1)
    ch   = hdr["channels"]
    iv   = hdr["interval_sec"]

    # Baseline
    baseline = None
    baseline_bytes = 0
    if "baseline" in hdr:
        bi = hdr["baseline"]
        nbl = bi.get("channels") or bi.get("count") or 0
        baseline_bytes = nbl * 4
        baseline = struct.unpack_from(f"<{nbl}I", buf, 8 + hlen)

    payload_off = 8 + hlen + baseline_bytes
    payload     = buf[payload_off:]

    # row_fields: строим lookup
    if ver >= 3 and "row_fields" in hdr:
        fields = {f["name"]: f for f in hdr["row_fields"]}
        stride = hdr.get("row_stride", 0)
        compressed = hdr.get("compressed", False)
    else:
        fields     = None
        stride     = hdr.get("row_stride", ch * 2)
        compressed = False

    def get_field(row_buf, off, dtype):
        if dtype == "uint16":  return struct.unpack_from("<H", row_buf, off)[0]
        if dtype == "uint32":  return struct.unpack_from("<I", row_buf, off)[0]
        if dtype == "float32": return struct.unpack_from("<f", row_buf, off)[0]
        raise ValueError(dtype)

    rows = []
    if not compressed:
        n = len(payload) // stride
        for i in range(n):
            rb = payload[i * stride:(i + 1) * stride]
            row = {}
            if fields:
                sf = fields["spectrum"]
                row["spectrum"] = struct.unpack_from(f"<{ch}H", rb, sf["offset"])
                for name, fd in fields.items():
                    if name == "spectrum": continue
                    row[name] = get_field(rb, fd["offset"], fd["dtype"])
            else:
                row["spectrum"] = struct.unpack_from(f"<{ch}H", rb, 0)
                dur_off = ch * 2
                if len(rb) >= dur_off + 2:
                    row["duration"] = struct.unpack_from("<H", rb, dur_off)[0]
                else:
                    row["duration"] = iv
            rows.append(row)
    else:
        # RLE-декодирование
        pos = 0
        raw = payload
        while pos < len(raw):
            spec = []
            while len(spec) < ch:
                v = struct.unpack_from("<H", raw, pos)[0]; pos += 2
                if v < 0x8000:
                    spec.append(v)
                elif v < 0xFFFF:
                    spec.extend([0] * (v & 0x7FFF))
            spec = tuple(spec[:ch])
            row = {"spectrum": spec}
            # фиксированные поля после спектра
            if fields:
                for name, fd in fields.items():
                    if name == "spectrum": continue
                    row[name] = get_field(raw, pos, fd["dtype"]); pos += 4
            rows.append(row)

    return hdr, rows, baseline


def row_timestamp(hdr, rows, index):
    """Unix-timestamp начала строки index (v2 реконструкция или v3 прямое поле)."""
    row = rows[index]
    if "timestamp" in row and row["timestamp"] > 0:
        return row["timestamp"]
    ts = hdr["started_at"]
    iv = hdr["interval_sec"]
    for j in range(index):
        d = rows[j].get("duration", iv)
        ts += d if d > 0 else iv
    return ts


def channel_to_kev(hdr, ch):
    cal = hdr.get("calibration")
    if not cal: return None
    return sum(a * ch**i for i, a in enumerate(cal))
```

---

## Калибровка: канал → энергия (кэВ)

```
E(ch) = a[0] + a[1]·ch + a[2]·ch² + …
```

`a = calibration` (массив коэффициентов, индекс = степень полинома).
Если поле отсутствует — ось X в номерах каналов.

---

## HTTP API устройства

### Список сегментов

```
GET /api/waterfall/segments
```

Ответ `200 application/json` — **массив** (пустой — `[]`):

```json
[
  {"name": "seg_00000.aswf", "idx": 0, "bytes": 1088200, "rows": 64, "finalized": true,
   "seg_seq": 41, "started_at": 1700000000, "clean": true, "fin_err": 0},
  {"name": "seg_00001.aswf", "idx": 1, "bytes": 53298, "rows": 1, "finalized": false,
   "seg_seq": 42, "started_at": null, "clean": null, "fin_err": null}
]
```

`finalized: false` — сегмент открыт; число строк вычислить по размеру.
`clean`: `true` — в конце файла верный трейлер, `false` — трейлера нет, `null` — файл до v6 или состояние неизвестно.

Входящие запросы Basic-авторизации не требуют; `delete` и `window` защищены CSRF-проверкой.

### Скачивание сегмента

```
GET /api/waterfall/segment?name=seg_00000.aswf
```

Ответ `200 application/octet-stream`; `503 segment-busy` с `Retry-After`, если файл занят.

### Удаление (подтверждение приёма)

```
POST /api/waterfall/segment/delete?name=seg_00000.aswf
```

`{"ok":true,"queued":true}` — принято в очередь (ещё не удалено); `not-deletable`; `503 busy`.

### Экспорт кольца ОЗУ в ASWF

```
GET /api/waterfall/export.aswf[?rows=N]
```

Ответ `200 application/octet-stream` — файл ASWF v6 с `kind="export"` и трейлером: строки кольца PSRAM (все или последние N), без baseline-секции.
Строка, вытесненная из кольца во время выдачи, пропускается: у следующей стоят биты 4 и 8, число пропущенных — в `rows_lost_in`.
Возвращает `404`, если данных ещё нет.

### Статус

`GET /api/waterfall/status` — поля v5 и `status_ver` (6), `rec_session`, `row_seq_next`, `rows_lost`, `seg_open_fail`, `fin_err`, `sat_rows`, `sat_lost`, `tail_lost`, `resync_no_row`, `seg_evicted_delivered`, `cleared_segs`. `seg_lost` — сегменты, найденные при загрузке пустыми; `seg_evicted` — удалены кольцом, из них `seg_evicted_delivered` уже были выгружены; `seg_dropped` — устаревший синоним `seg_lost`.

> **Примечание об именовании полей:** firmware использует `"name":"dose_rate"` с `"unit":"usv_h"` в `row_fields`;
> в документации применяется псевдоним `dose_rate_usv_h` для ясности. Парсер должен поддерживать оба варианта.

---

## Кольцевой буфер сегментов

Каждый сегмент: до 64 строк (~1 МБ payload), не более 10 минут записи.
При переполнении кольца — старейший сегмент удаляется автоматически.
Незакрытый сегмент (`finalized: false`) в лимит не входит.

---

## Склейка сегментов

> **Смена формата прошивки (#REC-14):** сегменты с разным `row_stride` (напр. v3 `16402`
> и v5 `16410`) склеивать в один файл **нельзя** — читатель раскладывает водопад по
> единому `row_stride` из шапки, и хвост после стыка станет кашей. Сборщик разводит
> несовпадающие форматы по отдельным файлам `<base>__s<stride>.aswf`; ниже — склейка
> сегментов **одного** формата.

Из каждого файла берётся только целое число строк — трейлер v6 и неполный хвост отбрасываются.

```python
import json, struct, zlib
from pathlib import Path

DROP = ("rec_session", "row_seq_first", "prev_rec_session", "prev_seg_seq", "prev_fin_err",
        "gap_causes", "rows_lost_before", "prev_session_rows_lost", "cleared_seq_min",
        "cleared_seq_max", "seg_seq", "total_at_open", "baseline_crc32", "hdr_crc32")

def split(buf):
    hlen = struct.unpack_from("<I", buf, 4)[0]
    hdr = json.JSONDecoder().raw_decode(buf[8:8 + hlen].decode("utf-8"))[0]
    base = (hdr.get("baseline") or {}).get("channels", 0) * 4
    p = 8 + hlen + base
    stride = hdr.get("row_stride", hdr["channels"] * 2)
    rows = buf[p:p + (len(buf) - p) // stride * stride]
    return hdr, buf[8 + hlen:p], rows, stride

def merge_aswf(paths_sorted, out_path):
    parts = [split(Path(p).read_bytes()) for p in paths_sorted]
    hdr, baseline, _, stride = parts[0]
    if any(s != stride or h.get("calibration") != hdr.get("calibration") for h, _, _, s in parts):
        raise ValueError("different row_stride or calibration: stitch into separate files")
    v6 = "hdr_crc32" in hdr
    if v6:
        for key in DROP:
            hdr.pop(key, None)
        hdr["kind"] = "stitched"
    hdr["saved_rows"] = hdr["saved_at"] = 0
    text = json.dumps(hdr, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    prefix = b"ASWF" + struct.pack("<I", 4096)
    if v6:
        body = text[:-1]
        text = body + b',"hdr_crc32":%d}' % zlib.crc32(prefix + body)
    Path(out_path).write_bytes(prefix + text.ljust(4096) + baseline + b"".join(r for _, _, r, _ in parts))
```

---

## Граничные случаи

| Ситуация | Поведение |
|----------|-----------|
| `saved_rows == 0` | Файл открыт. Для несжатых: вычислить из размера. |
| `saved_at == 0` | Время финализации неизвестно. |
| `duration == 0` | Подставить `interval_sec`. |
| `started_at == 0` | NTP не синхронизирован. Временна́я ось относительна. |
| `timestamp == 0` | Метка строки неизвестна (v3). Реконструировать через `started_at`. |
| `latitude/longitude == NaN` | Нет GPS-фикса. |
| `dose_rate_usv_h == NaN` | Дозиметр недоступен. |
| `temperature == NaN` | Прибор ещё не отдал температуру (v5). |
| `crc32` не совпал | Строка повреждена при передаче/хранении (v4+). |
| Неизвестные ключи JSON | Игнорировать (расширяемость). |
| Неизвестные поля в `row_fields` | Пропустить (неизвестный `offset`+`dtype`). |
| `hlen` ≠ 4096 | Использовать фактический `hlen`. |
| Усечённый хвост | `len(payload) % stride ≠ 0` → отбросить хвост. |
| `compressed: true` + baseline | Baseline без изменений (всегда несжатый). |

---

## Совместимость версий

| Парсер ↓ / Файл → | v1 | v2 | v3 (без baseline) | v3 (с baseline) |
|---|:---:|:---:|:---:|:---:|
| v1-парсер | ✅ | ⚠ (лишние 2 байта/строка → сдвиг) | ⚠ | ❌ |
| v2-парсер | ✅ | ✅ | ✅ (спектр+duration OK, новые поля пропускаются) | ❌ (baseline воспринимается как строки) |
| v3-парсер | ✅ | ✅ | ✅ | ✅ |

**v4 / v5:** парсер, который берёт `row_stride` из заголовка и смещения полей из
`row_fields`, открывает v4/v5 без правок — новые поля (`crc32`, `temperature`) описаны
в `row_fields`, неизвестные игнорируются. Парсер с хардкодом `stride=16402` прочитает
v4/v5 сдвинутой кашей — **всегда брать `row_stride` из шапки, offset'ы — из `row_fields`.**

Рекомендация: всегда проверять `"version"` перед парсингом.

---

## Таблица размеров строк

| Версия | Поля | Размер строки |
|--------|------|--------------|
| v1 | 8192 × uint16 | 16384 байт |
| v2 | спектр + duration (uint16) | 16386 байт |
| v3 minimal | спектр + duration + timestamp | 16390 байт |
| v3 full | + latitude + longitude + dose_rate | 16402 байт |
| v4 | v3 full + crc32 | 16406 байт |
| v5 | v3 full + temperature + crc32 | 16410 байт |
| v6 | v5 + rec_session, row_seq, row_flags, sat_ch, sat_lost | 16426 байт |
| v3/v5 compressed | переменная | — |
