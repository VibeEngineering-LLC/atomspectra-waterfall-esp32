# Third-party notices / Сторонние компоненты

Условия ниже относятся к сторонним частям бинарных прошивок из релизов `firmware-v*`. Собственный код проекта — по `LICENSE`.
The terms below apply to third-party parts of the binary firmware in the `firmware-v*` releases. The project's own code is covered by `LICENSE`.

Версии взяты из `dependencies.lock` текущей ветки; в старых релизах они могли отличаться. Состав не сверялся по map-файлам.
Versions are taken from `dependencies.lock` of the current branch; older releases may differ. The composition has not been checked against link maps.

## Компоненты / Components

- **ESP-IDF 5.4** — Apache-2.0, Espressif Systems (Shanghai) CO LTD. https://github.com/espressif/esp-idf
- **espressif/mdns 1.11.2** — Apache-2.0, Espressif Systems (Shanghai) CO LTD.
- **espressif/usb_host_cdc_acm 2.4.0** — Apache-2.0, Espressif Systems (Shanghai) CO LTD.
- **joltwallet/littlefs 1.22.1** — esp_littlefs: MIT, Copyright 2020 Brian Pugh; littlefs: BSD-3-Clause, Copyright (c) 2022, The littlefs authors; Copyright (c) 2017, Arm Limited.
- **FreeRTOS** (MIT), **lwIP** (BSD-3-Clause), **Mbed TLS** (Apache-2.0), **wpa_supplicant** (BSD-3-Clause), **cJSON** (MIT), **http_parser** (MIT), **TLSF** (BSD-3-Clause), **newlib** (лицензии типа BSD / BSD-style), библиотеки Wi-Fi и PHY от Espressif (Apache-2.0).

Тексты / texts: [`LICENSES/ESP-IDF-components.md`](LICENSES/ESP-IDF-components.md), [`LICENSES/Apache-2.0.txt`](LICENSES/Apache-2.0.txt).
