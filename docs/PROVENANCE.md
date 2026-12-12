# Provenance of published facts / Происхождение опубликованных сведений

This journal covers only the facts listed in the table below. It makes no statement about other information in the
repository.
Журнал охватывает только факты из таблицы ниже. Об остальных сведениях репозитория он ничего не утверждает.

## Methods / Способы

| Code | Method / Способ |
|---|---|
| DOC | Manufacturer's document on commands and tuning of the analyser, see "Sources" in [PROTOCOL.md](../PROTOCOL.md) / документ изготовителя о командах и настройке анализатора (раздел «Источники») |
| PROBE | Requests sent to the author's own device by the project's own firmware / запросы к своему прибору собственной прошивкой |
| HW | Inspection of the author's own hardware / осмотр своего оборудования |
| OSS | Open-source project: BecqMoni (GPL-2.0), <https://github.com/Am6er/BecqMoni> / открытый проект |

## Log / Журнал

| Fact / Факт | Where / Где | Method | Source / Источник | Date | Verified |
|---|---|---|---|---|---|
| Прибор виден по USB как FTDI FT232R `0403:6001`, скорость 600000 бод | `INSTALL.md:16,259-266` | HW + PROBE | свой прибор | — | yes |
| Пакет shproto: начало `0xFF 0xFE`, команда, данные, CRC16 Modbus, конец `0xA5`; экранирование `0xFD` с инверсией байта | `PROTOCOL.md:144-163`, `components/shproto/` | DOC | документ изготовителя | 2026-06-24 | yes |
| Коды пакетов `0x01`–`0x04` | `PROTOCOL.md:165-172` | DOC | документ изготовителя | 2026-06-24 | yes |
| Пакет гистограммы: смещение uint16 LE и каналы uint32 LE | `PROTOCOL.md:174-190` | DOC | документ изготовителя | 2026-06-24 | yes |
| Пакет статуса: время, загрузка, CPS, отбракованные импульсы, ширина импульсов | `PROTOCOL.md:192-202` | DOC + OSS | документ изготовителя; толкование поля отбракованных импульсов — BecqMoni | 2026-06-24 | yes |
| Текстовые команды управления набором (`-sta`, `-sto`, `-sho`, `-stt`, `-rst`) и `-inf` | `PROTOCOL.md:36-43`, `PROTOCOL.md:103-107` | DOC | документ изготовителя | 2026-06-24 | yes |
| Оценка мёртвого времени `(RISE+FALL+1)/F` на импульс | `PROTOCOL.md:204-209` | OSS | метод BecqMoni | — | yes |
| Ответ `-inf` содержит таблицу pile-up и температурную компенсацию MAX, но не компенсацию базовой линии (`-tc_pot?`) | `KNOWN_ISSUES.md:92-97` | PROBE | свой прибор | — | yes |
| Считывание калибровки и серийного номера, старт и стоп набора работают на приборе | `docs/releases/v1.2.28.md:52`, `docs/releases/v1.2.29.md:93` | PROBE | свой прибор | — | yes |
