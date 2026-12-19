#include "lan.h"
#include "atomspectra.h"
#include "spectrogram.h"   // #FW-55 (P-016): spectrogram_prepare_reboot()
#include "wifi_reconnect_plan.h"  // AWF-2a (#1): расписание пауз реконнекта
#include "wifi_return_plan.h"     // AWF-2a (#2): решение о возврате из Field AP
#include "boot_config.h"          // AWF-2a доработка: настройка ap_fallback
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_timer.h"       // #FIELD-2: fallback-таймер STA→AP
#include "nvs_flash.h"
#include "esp_http_server.h"
#include "mdns.h"
#include "mdns_txt_plan.h"        // 1.2.39: TXT службы _atomspectra._tcp (host-pure)
#include "esp_mac.h"
#include "esp_app_desc.h"         // 1.2.39: версия прошивки для TXT fw
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/sockets.h"
#include <string.h>

static const char *TAG = "wifi_mgr";

static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0

// AWF-2a (#1): счётчик попыток (индекс в расписании пауз) и таймер,
// планирующий следующий esp_wifi_connect() без блокировки обработчика событий.
// P1 (независимое ревью f091b01): счётчик неудачных попыток возврата в STA
// из fallback Field AP — растёт, если после esp_restart() в STA плата снова
// свалилась в fallback (SSID виден, но не держится: пароль/DHCP). Сброс —
// только по IP_EVENT_STA_GOT_IP (см. wifi_return_plan.h).
static uint32_t s_return_fail_count = 0;
// AWF-2a доработка: STA хоть раз получила IP в ЭТОЙ загрузке (сбрасывается
// ребутом) — вход в решение wifi_reconnect_should_fallback().
static bool s_got_ip_this_boot = false;
// Диагностика застревания в Field AP (живой тест 25.09): причина последнего
// блока возврата, для /api/system. Лог — только при смене причины.
static const char *s_return_block_reason = "none";

static int s_retry_count = 0;
static int s_setup_auth_fails = 0;   // #AWF-F1: отказы «неверный пароль» (wifi_setup_fail_bump)
static int64_t s_disconnect_started_us = 0;   // 0 = сейчас не в серии реконнектов
static esp_timer_handle_t s_reconnect_timer = NULL;

// #FIELD-2a (ревью-2): единый источник порога — WIFI_RECONNECT_FALLBACK_S
// (wifi_reconnect_plan.h, 300с) для ПОДТВЕРЖДЁННОЙ сети, а не своя константа. Было 90с —
// короче расписания реконнекта (WIFI_RECONNECT_STEPS, сумма пауз 108с), из-за чего
// startup-таймер уводил плату в Field AP раньше событийного пути: "моргнул свет",
// роутер поднимается 1-2 мин — 90с не хватало. #AWF-WIFI-1: для НЕПРОВЕРЕННОЙ сети из
// портала — отдельный срок WIFI_SETUP_FALLBACK_S (120с = 108с расписания + запас 12с,
// строго больше расписания), выбор — wifi_fallback_timeout_s(s_unverified).

// #FIELD-1: текущий сетевой режим. Дефолт STA, устанавливается в развилке init.
static net_run_mode_t s_mode = NET_MODE_STA;

// #FIELD-1/#SEC-2: параметры полевого AP (дефолты — из ТЗ разд. 9).
#define AP_SSID_DEFAULT "AtomSpectra-Outdoor"
#define AP_PASS_DEFAULT "atomspectra"
// +1: nvs_get_str требует место под завершающий NUL (SSID 32 Б / пароль 64 символа).
static char s_ap_ssid[WIFI_SSID_MAX + 1] = AP_SSID_DEFAULT;
static char s_ap_pass[WIFI_PASS_MAX + 1] = AP_PASS_DEFAULT;
static bool s_ap_pass_default = true;   // #SEC-2: пароль AP не менялся
static bool s_ap_forced = false;        // #FIELD-6: field_ap липкий (ap_mode=1) vs fallback

static esp_timer_handle_t s_fallback_timer = NULL;

/* ---- DNS captive portal ---- */

static void dns_captive_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = INADDR_ANY
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    uint8_t rx[512], tx[512];
    while (1) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int len = recvfrom(sock, rx, sizeof(rx), 0,
                           (struct sockaddr *)&client, &clen);
        if (len < 12) continue;
        // P2-2: ниже к ответу дописываются 16 байт A-записи (off = len + 16).
        // Без этой проверки запрос длиной > sizeof(tx)-16 переполнил бы tx[].
        if (len > (int)sizeof(tx) - 16) continue;

        memcpy(tx, rx, len);
        tx[2] = 0x80 | (rx[2] & 0x79);
        tx[3] = 0x80;
        tx[6] = 0; tx[7] = 1;

        int off = len;
        tx[off++] = 0xC0; tx[off++] = 0x0C;
        tx[off++] = 0x00; tx[off++] = 0x01;
        tx[off++] = 0x00; tx[off++] = 0x01;
        tx[off++] = 0x00; tx[off++] = 0x00;
        tx[off++] = 0x00; tx[off++] = 0x3C;
        tx[off++] = 0x00; tx[off++] = 0x04;
        tx[off++] = 192;  tx[off++] = 168;
        tx[off++] = 4;    tx[off++] = 1;

        sendto(sock, tx, off, 0,
               (struct sockaddr *)&client, clen);
    }
}

/* ---- Captive setup portal HTTP (свежая плата, NET_MODE_SETUP) ---- */

static esp_err_t handle_setup_root(httpd_req_t *req)
{
    extern const uint8_t setup_html_start[] asm("_binary_setup_html_start");
    extern const uint8_t setup_html_end[]   asm("_binary_setup_html_end");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, (const char *)setup_html_start,
                    setup_html_end - setup_html_start);
    return ESP_OK;
}

static esp_err_t handle_setup_scan(httpd_req_t *req)
{
    wifi_scan_config_t scan_cfg = { .show_hidden = false };
    esp_wifi_scan_start(&scan_cfg, true);

    uint16_t num = 0;
    esp_wifi_scan_get_ap_num(&num);
    if (num > 20) num = 20;

    wifi_ap_record_t *records = calloc(num, sizeof(wifi_ap_record_t));
    if (!records) {
        httpd_resp_sendstr(req, "[]");
        return ESP_OK;
    }
    esp_wifi_scan_get_ap_records(&num, records);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < num; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", (char *)records[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", records[i].rssi);
        cJSON_AddNumberToObject(item, "auth", records[i].authmode);
        cJSON_AddItemToArray(arr, item);
    }
    free(records);

    char *json = cJSON_PrintUnformatted(arr);
    httpd_resp_set_type(req, "application/json");
    if (!json) httpd_resp_set_status(req, "503 Service Unavailable");   // F-09 (остаток класса): нет памяти на JSON
    httpd_resp_sendstr(req, json ? json : "{\"ok\":false,\"err\":\"oom\"}");
    free(json);
    cJSON_Delete(arr);
    return ESP_OK;
}

static esp_err_t handle_setup_connect(httpd_req_t *req)
{
    char body[256] = {0};
    int recv_len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (recv_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty");
        return ESP_FAIL;
    }
    body[recv_len] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad JSON");
        return ESP_FAIL;
    }

    const char *ssid = cJSON_GetStringValue(
        cJSON_GetObjectItem(root, "ssid"));
    const char *pass = cJSON_GetStringValue(
        cJSON_GetObjectItem(root, "pass"));

    if (!ssid || !wifi_ssid_len_ok(strlen(ssid))) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No SSID / SSID too long (1-32)");
        return ESP_FAIL;
    }
    if (pass && !wifi_pass_ok(pass)) {   // F4: 1-7 символов IDF отвергает; 64 — только hex
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Password: empty, 8-63 ASCII chars or 64 hex");
        return ESP_FAIL;
    }

    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "ssid", ssid);
        // P2-6 / #SEC-1: пароль WiFi пишется в NVS открытым текстом. Любой с
        // физическим доступом к плате может вычитать flash
        // (esptool read_flash 0x9000 0x6000 nvs.bin) и достать пароль строкой —
        // шифрования нет. Это осознанный компромисс для модели "доверенный
        // домашний LAN". Единственная корректная защита — включить шифрование
        // flash (NVS-encryption работает поверх него): заготовка
        // CONFIG_SECURE_FLASH_ENC_ENABLED + CONFIG_NVS_ENCRYPTION лежит
        // закомментированной в sdkconfig.defaults. ⚠ Необратимо (прожигает eFuse),
        // поэтому по умолчанию выкл — это gate оператора, здесь не трогаем.
        // Подробности и последствия — INSTALL.md, раздел "9. Безопасность".
        nvs_set_str(nvs, "pass", pass ? pass : "");
        nvs_set_u8(nvs, "unver", 1);   // #AWF-F1: сеть не проверена до первой выданной IP
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG, "WiFi config saved: SSID=%s", ssid);
    }

    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");

    spectrogram_prepare_reboot();   // #FW-55 (P-016): не терять открытый сегмент
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

// #FIELD-2c: из setup-портала — «Работать без роутера (полевой режим)».
// Ставит forced-флаг Outdoor и ребутит: свежая плата сразу в поле без домашней сети.
static esp_err_t handle_setup_field(httpd_req_t *req)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "ap_mode", 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    ESP_LOGI(TAG, "FIELD-2c: field mode requested from setup -> reboot");
    spectrogram_prepare_reboot();   // #FW-55 (P-016): не терять открытый сегмент
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

static esp_err_t handle_setup_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_sendstr(req, "");
    return ESP_OK;
}

static void start_captive_portal(void)
{
    s_mode = NET_MODE_SETUP;

    esp_netif_create_default_wifi_ap();

    wifi_config_t ap_config = {
        .ap = {
            .ssid = "AtomSpectra-Setup",
            .channel = 1,
            .authmode = WIFI_AUTH_OPEN,
            .max_connection = 4,
        }
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Setup AP: SSID=AtomSpectra-Setup, IP=192.168.4.1");

    xTaskCreate(dns_captive_task, "dns_captive", 4096, NULL, 5, NULL);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    config.uri_match_fn = httpd_uri_match_wildcard;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        const httpd_uri_t uris[] = {
            {"/",              HTTP_GET,  handle_setup_root,     NULL},
            {"/api/scan",      HTTP_GET,  handle_setup_scan,     NULL},
            {"/api/connect",   HTTP_POST, handle_setup_connect,  NULL},
            {"/api/field-mode",HTTP_POST, handle_setup_field,    NULL},  // #FIELD-2c
            {"/*",             HTTP_GET,  handle_setup_redirect, NULL},
        };
        // issue #52b (sweep-B задача 7): громкий ESP_LOGE вместо тихого 404.
        for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
            esp_err_t rerr = httpd_register_uri_handler(server, &uris[i]);
            if (rerr != ESP_OK)
                ESP_LOGE(TAG, "issue#52b: register '%s' failed: %s",
                         uris[i].uri, esp_err_to_name(rerr));
        }
        ESP_LOGI(TAG, "Captive portal started");
    }
}

/* ---- mDNS (atomspectra.local) ---- */

#define MDNS_AT_SVC   "_atomspectra"
#define MDNS_AT_PROTO "_tcp"
static char s_mdns_sn[64];                 // опубликованный sn ("" — ключа в TXT нет)
static esp_timer_handle_t s_mdns_sn_timer;

// 1.2.39: серийник прибора появляется после ответа прибора — обновляем TXT `sn` на лету (раз в 5 с, без перезапуска mDNS)
static void mdns_sn_poll(void *arg)
{
    (void)arg;
    char sn[64];
    spectrum_get_serial(sn, sizeof sn);
    if (!mdns_txt_sn_changed(s_mdns_sn, sn)) return;
    esp_err_t e = sn[0] ? mdns_service_txt_item_set(MDNS_AT_SVC, MDNS_AT_PROTO, "sn", sn)
                        : mdns_service_txt_item_remove(MDNS_AT_SVC, MDNS_AT_PROTO, "sn");
    if (e == ESP_OK) snprintf(s_mdns_sn, sizeof s_mdns_sn, "%s", sn);
}

static void start_mdns(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed: %s", esp_err_to_name(err));
        return;
    }
    mdns_hostname_set("atomspectra");
    mdns_instance_name_set("AtomSpectra Gateway");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    // 1.2.39: служба для списка плат в клиенте (BecqMoni); плату различают по TXT sn
    char sn[64];
    spectrum_get_serial(sn, sizeof sn);
    mdns_txt_kv_t kv[MDNS_TXT_MAX];
    const esp_app_desc_t *ad = esp_app_get_description();
    size_t n = mdns_txt_plan(sn, ad ? ad->version : NULL, 80, kv);
    {
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK && n < MDNS_TXT_MAX) {
        kv[n].key = "mac";
        snprintf(kv[n].val, sizeof kv[n].val, "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        n++;
    }
}
    mdns_txt_item_t items[MDNS_TXT_MAX];
    for (size_t i = 0; i < n; i++) { items[i].key = kv[i].key; items[i].value = kv[i].val; }
    if (mdns_service_add(NULL, MDNS_AT_SVC, MDNS_AT_PROTO, TCP_BRIDGE_PORT, items, n) == ESP_OK)
        snprintf(s_mdns_sn, sizeof s_mdns_sn, "%s", sn);
    if (!s_mdns_sn_timer) {
        const esp_timer_create_args_t ta = { .callback = mdns_sn_poll, .name = "mdns_sn" };
        if (esp_timer_create(&ta, &s_mdns_sn_timer) == ESP_OK) esp_timer_start_periodic(s_mdns_sn_timer, 5000000);
    }
    ESP_LOGI(TAG, "mDNS started: http://atomspectra.local/");
}

/* ---- Полевой AP (Outdoor, NET_MODE_FIELD_AP) ---- */

// #FIELD-1/#SEC-2: подтянуть SSID/пароль AP из NVS (иначе — документированные дефолты).
static void load_ap_config(void)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) return;
    size_t len = sizeof(s_ap_ssid);
    nvs_get_str(nvs, "ap_ssid", s_ap_ssid, &len);   // not-found → дефолт цел
    len = sizeof(s_ap_pass);
    if (nvs_get_str(nvs, "ap_pass", s_ap_pass, &len) == ESP_OK)
        s_ap_pass_default = false;                   // пароль был задан оператором
    nvs_close(nvs);
}

// #FIELD-1: полевой AP-режим. AP-only (не APSTA), полный Web UI поднимает main.c.
// DNS-hijack + mDNS здесь; captive-пробы и REST — в web_server (#FIELD-4).
static void start_field_ap(void)
{
    s_mode = NET_MODE_FIELD_AP;
    load_ap_config();

    esp_netif_create_default_wifi_ap();

    wifi_config_t ap = {
        .ap = {
            .channel        = 1,   // #FIELD-1/A10: мягкое требование (AP-only гарантирует)
            .max_connection = 4,
            .authmode = (strlen(s_ap_pass) >= 8) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
        }
    };
    strlcpy((char *)ap.ap.ssid, s_ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(s_ap_ssid);
    strlcpy((char *)ap.ap.password, s_ap_pass, sizeof(ap.ap.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "FIELD-1: Outdoor AP up: SSID=%s auth=%s IP=192.168.4.1",
             s_ap_ssid, (ap.ap.authmode == WIFI_AUTH_OPEN) ? "OPEN" : "WPA2");

    xTaskCreate(dns_captive_task, "dns_captive", 4096, NULL, 5, NULL);
    start_mdns();
}

/* ---- STA fallback → полевой AP (FIELD-2a, способ A4: ребут+одноразовый флаг) ---- */

static bool s_fb_rebooting;
static void fb_reboot_now(void);
static bool s_unverified;   // #AWF-F1: сеть из портала ещё не проверена (NVS wifi/unver)

// #AWF-F1: сеть из портала не подключилась — стереть её и открыть портал заново.
static void return_to_setup_and_reboot(void)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_erase_key(nvs, "ssid");
        nvs_erase_key(nvs, "pass");
        nvs_erase_key(nvs, "unver");
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGW(TAG, "AWF-F1: new network did not connect -> setup portal");
    fb_reboot_now();
}

static void fb_reboot_task(void *arg)
{
    (void)arg;
    spectrogram_prepare_reboot();
    esp_restart();
}

static void set_fb_flag_and_reboot(void)
{
    if (s_fb_rebooting) return;   // F5: ребут уже идёт (return_to_setup стёр сеть) — ap_fb_once не писать
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "ap_fb_once", 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGW(TAG, "FIELD-2a: STA no IP -> reboot into field AP");
    fb_reboot_now();
}

static void fb_reboot_now(void)
{
    if (s_fb_rebooting) return;
    s_fb_rebooting = true;
    /* #RB-STK-1: вызывают esp_timer (стек 3584) и sys_evt (4096) — подготовка с LittleFS и записью опоры идёт в своей задаче */
    if (xTaskCreate(fb_reboot_task, "fb_reboot", 6144, NULL, 5, NULL) == pdPASS) return;

    ESP_LOGE(TAG, "fb_reboot task create failed -- rebooting from this context");
    spectrogram_prepare_reboot();
    esp_restart();
}

static void fallback_timer_cb(void *arg)
{
    (void)arg;
    if (s_got_ip_this_boot) return;   // #AWF-WIFI-1 (W-4): IP уже была — таймер опоздал к GOT_IP
    if (!wifi_is_connected() && !lan_online()) {
        if (s_unverified) return_to_setup_and_reboot();   // #AWF-F1
        else set_fb_flag_and_reboot();
    }
}

// AWF-2a финал (решение оператора 25.09): настройка «Переходить в Field AP при
// потере Wi-Fi» из /api/boot-config — по умолчанию ВЫКЛ (отсутствующий ключ
// в NVS = false, прямая семантика, см. boot_config.h). Страховка (STA без IP
// 300с → Field AP) не зависит от этого флага, читается отдельно.
static bool ap_fallback_enabled(void)
{
    boot_config_t bc;
    boot_config_load(&bc);
    return bc.field_ap_fallback_enabled;
}

const char *wifi_manager_return_block_reason(void)
{
    return s_return_block_reason;
}
// Лог ТОЛЬКО при смене причины (живой тест 25.09: 11 мин застревания не
// оставили следа — молчаливые ранние выходы). Не чаще раза на причину.
static void note_return_block(const char *reason)
{
    if (s_return_block_reason != reason) {
        ESP_LOGW(TAG, "FIELD return blocked: %s", reason);
        s_return_block_reason = reason;
    }
}

// AWF-2a (#1): очередная попытка по расписанию пауз — не блокирует обработчик
// событий (эта функция сама вызывается из таска esp_timer, не из handler'а).
static void ensure_reconnect_timer(void);
static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (wifi_is_connected()) return;
    if (esp_wifi_connect() != ESP_OK) {   // F6: события DISCONNECTED не будет — перепланировать самим
        ensure_reconnect_timer();
        if (s_reconnect_timer) {
            uint32_t d = wifi_reconnect_delay_s(s_retry_count);
            s_retry_count++;
            esp_timer_start_once(s_reconnect_timer, (uint64_t)d * 1000000);
        }
    }
}

/* ---- STA mode ---- */

// Таймер создаётся лениво (esp_wifi_connect() ещё не звали до первого
// STA_DISCONNECTED) — обычный esp-idf идиом, ошибку создания просто логируем.
static void ensure_reconnect_timer(void)
{
    if (s_reconnect_timer) return;
    const esp_timer_create_args_t targs = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconnect",
    };
    if (esp_timer_create(&targs, &s_reconnect_timer) != ESP_OK)
        ESP_LOGE(TAG, "reconnect timer create failed");
}

// P1: STA реально держит IP — закрыть серию неудачных попыток возврата.
static void wifi_return_note_connected(void)
{
    s_return_fail_count = 0;
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_set_u8(nvs, "ret_fail", 0);
    nvs_erase_key(nvs, "ret_pend");   // ENOENT молча проглатывается esp-idf
    nvs_commit(nvs);
    nvs_close(nvs);
}

// P1: вызывать РОВНО когда плата входит в fallback Field AP (ap_fb_once).
// ret_pend от прошлой попытки возврата означает, что STA не удержалась —
// бампим счётчик задержки; иначе (обычный первый уход в поле) счётчик не
// трогаем, только подгружаем его текущее значение в RAM.
static void wifi_return_note_fallback_entered(void)
{
    uint8_t ret_pend = 0, ret_fail = 0;
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) != ESP_OK) { s_return_fail_count = 0; return; }
    nvs_get_u8(nvs, "ret_pend", &ret_pend);
    nvs_get_u8(nvs, "ret_fail", &ret_fail);
    if (ret_pend) {
        ret_fail = (uint8_t)wifi_return_fail_count_bump(ret_fail);
        nvs_set_u8(nvs, "ret_fail", ret_fail);
        nvs_erase_key(nvs, "ret_pend");
    }
    nvs_commit(nvs);
    nvs_close(nvs);
    s_return_fail_count = ret_fail;
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)data;
        uint8_t reason = disc ? disc->reason : 0;
        ESP_LOGW(TAG, "STA disconnected reason=%u", (unsigned)reason);
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        // AWF-2a (#1): нарастающие паузы (esp_timer, не блокируя handler) вместо
        // немедленных попыток подряд — короткая перезагрузка роутера не должна
        // уводить плату в поле раньше, чем роутер успевает подняться.
        if (s_disconnect_started_us == 0) s_disconnect_started_us = esp_timer_get_time();
        uint32_t elapsed_s = (uint32_t)((esp_timer_get_time() - s_disconnect_started_us) / 1000000);
        s_setup_auth_fails = wifi_setup_fail_bump(s_setup_auth_fails, reason);
        if (!lan_online() && wifi_setup_should_return(s_unverified, s_got_ip_this_boot, s_setup_auth_fails, elapsed_s)) {
            return_to_setup_and_reboot();   // #AWF-F1
        } else if (!lan_online() && wifi_reconnect_should_fallback(ap_fallback_enabled(), s_got_ip_this_boot, elapsed_s)) {
            ESP_LOGE(TAG, "WiFi down %us (reason=%u) -> field AP", (unsigned)elapsed_s, (unsigned)reason);
            set_fb_flag_and_reboot();
        } else {
            uint32_t delay_s = wifi_reconnect_delay_s(s_retry_count);
            s_retry_count++;
            ensure_reconnect_timer();
            if (s_reconnect_timer) {
                esp_timer_stop(s_reconnect_timer);   // на случай уже взведённого (idempotent)
                esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_s * 1000000);
            }
            ESP_LOGW(TAG, "Reconnect in %us (attempt %d, down %us, reason=%u)",
                     (unsigned)delay_s, s_retry_count, (unsigned)elapsed_s, (unsigned)reason);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_got_ip_this_boot = true;   // AWF-2a доработка
        // #AWF-WIFI-1 (W-4): сначала остановить fallback-таймер, и только потом снимать s_unverified,
        // иначе сработавший в этот момент таймер увидел бы unverified=false и ушёл в Field AP.
        if (s_fallback_timer) esp_timer_stop(s_fallback_timer);
        if (s_unverified) {          // #AWF-F1: сеть подтверждена
            s_unverified = false;
            nvs_handle_t uv;
            if (nvs_open("wifi", NVS_READWRITE, &uv) == ESP_OK) { nvs_erase_key(uv, "unver"); nvs_commit(uv); nvs_close(uv); }
        }
        s_retry_count = 0;
        s_setup_auth_fails = 0;
        s_disconnect_started_us = 0;   // AWF-2a (#1): серия реконнектов закрыта
        if (s_reconnect_timer) esp_timer_stop(s_reconnect_timer);
        wifi_return_note_connected();  // P1: единственная точка сброса ret_fail/ret_pend
        // #FIELD-2a: fallback-таймер уже остановлен выше (до сброса s_unverified)
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

void wifi_manager_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // #FIELD-2: режимные флаги NVS
    uint8_t ap_mode = 0, ap_fb_once = 0;
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "ap_mode", &ap_mode);
        nvs_get_u8(nvs, "ap_fb_once", &ap_fb_once);
        uint8_t unver = 0;
        nvs_get_u8(nvs, "unver", &unver);
        s_unverified = (unver != 0);
        nvs_close(nvs);
    }

    // #FIELD-2a: одноразовый fallback после неудачной STA — войти в поле, сбросить флаг.
    // Не липкий: следующий ребут снова пробует STA (FIELD-3).
    if (ap_fb_once) {
        wifi_return_note_fallback_entered();   // P1: детектирует неудачную попытку возврата
        if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
            nvs_erase_key(nvs, "ap_fb_once");
            nvs_commit(nvs);
            nvs_close(nvs);
        }
        ESP_LOGW(TAG, "FIELD-2a: entering field AP (one-shot fallback, ret_fail=%u)",
                 (unsigned)s_return_fail_count);
        s_ap_forced = false;   // #FIELD-6: это fallback, не липкий forced
        start_field_ap();
        return;
    }

    // #FIELD-2b: forced Outdoor (липкий; снимается переключателем Indoor/Outdoor в UI).
    if (ap_mode) {
        ESP_LOGI(TAG, "FIELD-2b: forced Outdoor (ap_mode=1)");
        s_ap_forced = true;    // #FIELD-6: липкий forced (снимается переключателем)
        start_field_ap();
        return;
    }

    // STA-конфиг из NVS
    wifi_config_t wifi_config = {0};
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        // F3: буферы с местом под NUL (sta.ssid[32]/password[64] его не вмещают), затем memcpy.
        char ssid_buf[WIFI_SSID_MAX + 1] = {0}, pass_buf[WIFI_PASS_MAX + 1] = {0};
        size_t len = sizeof(ssid_buf);
        nvs_get_str(nvs, "ssid", ssid_buf, &len);
        len = sizeof(pass_buf);
        nvs_get_str(nvs, "pass", pass_buf, &len);
        nvs_close(nvs);
        memcpy(wifi_config.sta.ssid, ssid_buf, WIFI_SSID_MAX);
        memcpy(wifi_config.sta.password, pass_buf, WIFI_PASS_MAX);
        ESP_LOGI(TAG, "WiFi from NVS: SSID=%s", ssid_buf);
    }

    if (wifi_config.sta.ssid[0] == 0) {
        ESP_LOGW(TAG, "No WiFi config, starting setup captive portal");
        start_captive_portal();
        return;
    }

    // #FIELD-1: Indoor (STA) + fallback-таймер wifi_fallback_timeout_s() (FIELD-2a; 120 с непроверенная сеть, 300 с подтверждённая).
    esp_event_handler_instance_t inst_any, inst_got_ip;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
        &wifi_event_handler, NULL, &inst_any);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
        &wifi_event_handler, NULL, &inst_got_ip);

    esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    esp_err_t cfg_err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (cfg_err != ESP_OK) {   // F4: отвергнутый конфиг (пароль 1-7 и т.п.) — не abort, а портал
        ESP_LOGE(TAG, "STA config rejected: %s -> erase network, setup portal", esp_err_to_name(cfg_err));
        return_to_setup_and_reboot();
        return;
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    /* #PERF-5: дефолтный для STA MIN_MODEM power save даёт джиттер ICMP/HTTP RTT
     * на idle-плате почти без потерь. Trade-off: выше потребление в STA.
     * Не критично для загрузки — при ошибке продолжаем на дефолтном PS. */
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps(NONE) failed: %s, keeping default PS",
                 esp_err_to_name(ps_err));
    } else {
        wifi_ps_type_t ps = WIFI_PS_NONE;
        if (esp_wifi_get_ps(&ps) == ESP_OK) {
            ESP_LOGI(TAG, "WiFi PS mode=%d (0=NONE)", (int)ps);
        }
    }

    start_mdns();
    s_mode = NET_MODE_STA;

    // fallback-таймер: нет IP за wifi_fallback_timeout_s(s_unverified) -> ребут (портал для
    // непроверенной сети, полевой AP для подтверждённой). s_unverified прочитан из NVS выше
    // (старт таймера строго после чтения — проверяет wiring_check.sh).
    const esp_timer_create_args_t targs = {
        .callback = fallback_timer_cb,
        .name = "wifi_fb",
    };
    if (esp_timer_create(&targs, &s_fallback_timer) == ESP_OK)
        esp_timer_start_once(s_fallback_timer, (uint64_t)wifi_fallback_timeout_s(s_unverified) * 1000000);

    // sta.ssid[32] может не содержать NUL (32-байтный SSID) -> %s зашёл бы в password[].
    ESP_LOGI(TAG, "WiFi STA starting, SSID=%.*s (fallback %us, unverified=%d)",
             (int)strnlen((const char *)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid)),
             (const char *)wifi_config.sta.ssid, (unsigned)wifi_fallback_timeout_s(s_unverified), (int)s_unverified);
}

bool wifi_is_connected(void)
{
    return (xEventGroupGetBits(s_wifi_events) & WIFI_CONNECTED_BIT) != 0;
}

net_run_mode_t wifi_manager_mode(void)
{
    return s_mode;
}

bool wifi_manager_is_ap_mode(void)
{
    return s_mode != NET_MODE_STA;   // FIELD_AP или SETUP
}

int wifi_manager_ap_clients(void)
{
    if (s_mode == NET_MODE_STA) return -1;
    wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) == ESP_OK) return list.num;
    return 0;
}

const char *wifi_manager_ap_ssid(void)
{
    if (s_mode == NET_MODE_FIELD_AP) return s_ap_ssid;
    if (s_mode == NET_MODE_SETUP)    return "AtomSpectra-Setup";
    return "";
}

bool wifi_manager_ap_forced(void)
{
    return s_ap_forced;
}

bool wifi_manager_ap_pass_is_default(void)
{
    return s_ap_pass_default;
}

// AWF-2a (#2): сохранённый SSID из NVS, куда его пишет handle_setup_connect().
// Пусто, если плата ни разу не настраивалась на роутер (свежая/только-forced-AP).
static bool load_saved_sta_ssid(char *out, size_t out_sz)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t len = out_sz;
    esp_err_t err = nvs_get_str(nvs, "ssid", out, &len);
    nvs_close(nvs);
    return err == ESP_OK && out[0] != '\0';
}

// Временно расширяет режим до APSTA (HTTP-активности и обмена по TCP-мосту 10 мин
// нет — проверено вызывающим; простаивающий клиент моста при смене канала может
// оборваться), сканирует эфир на конкретный SSID и возвращает AP-only режим.
// AP на время скана может уйти на другой канал (esp-idf так и работает) —
// поэтому вызывающий обязан гарантировать отсутствие клиентов заранее.
static bool scan_for_saved_ssid(const char *ssid)
{
    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) return false;
    wifi_scan_config_t scan_cfg = { .ssid = (uint8_t *)ssid, .show_hidden = true };
    bool found = false;
    if (esp_wifi_scan_start(&scan_cfg, true) == ESP_OK) {
        uint16_t num = 0;
        esp_wifi_scan_get_ap_num(&num);
        found = (num > 0);
    }
    esp_wifi_set_mode(WIFI_MODE_AP);
    return found;
}

// Сканирует и решает, перепроверив активность ПОСЛЕ скана (F8, итоговое
// ревью 25.09: раньше переиспользовался снимок activity ДО скана — скан
// блокирующий (esp_wifi_scan_start(...,true)), активность во время него не
// видна, комментарий "перепроверка" был декоративным. Теперь свежий снимок.
static void wifi_return_finish(bool entered_by_fallback, const char *ssid)
{
    bool found = scan_for_saved_ssid(ssid);
    bool quiet_now = web_server_http_activity_quiet(WIFI_RETURN_ACTIVITY_QUIET_MS);
    if (!wifi_return_should_reboot_to_sta(entered_by_fallback, quiet_now, found)) {
        note_return_block(found ? "activity" : "ssid_not_found");
        return;
    }
    // Н-5.2: клиент моста мог подключиться за время блокирующего скана.
    if (tcp_bridge_client_active(WIFI_RETURN_BRIDGE_IDLE_MS)) {
        note_return_block("bridge");
        return;
    }

    ESP_LOGW(TAG, "FIELD-2a: saved SSID '%s' visible again, HTTP quiet -> reboot to STA", ssid);
    // P1: помечаем ПОПЫТКУ до ребута — если STA не удержится и плата опять
    // свалится в fallback, wifi_return_note_fallback_entered() увидит флаг и
    // взведёт бэкофф. Успешный коннект чистит флаг сам (wifi_return_note_connected).
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "ret_pend", 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    spectrogram_prepare_reboot();
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

// AWF-2a (#2): вызывать периодически (раз в 2-3 мин, main.c tick) только в
// Field AP. Возврат — исключительно когда SSID РЕАЛЬНО увиден сканированием,
// клиентов нет и вход был по fallback (не forced Outdoor, тот липкий).
void wifi_manager_try_return_to_sta(void)
{
    if (s_mode != NET_MODE_FIELD_AP) return;
    bool entered_by_fallback = !s_ap_forced;
    if (!entered_by_fallback) { note_return_block("mode"); return; }

    // P1: бэкофф от начала ЭТОЙ Field-AP сессии (esp_timer сбрасывается на
    // каждом ребуте, ret_fail персистентен в NVS) — не сканировать/не решать
    // о возврате, пока не прошёл нужный интервал после N неудачных попыток.
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (!wifi_return_backoff_elapsed(s_return_fail_count, now_ms, 0)) {
        note_return_block("backoff");
        return;
    }
    // F1 (итоговое ревью 25.09): блокирует АКТИВНОСТЬ на уровне СОКЕТА (см.
    // main/http_activity_plan.h) — открытый keep-alive/WS держит активность
    // БЕЗУСЛОВНО, не по метке момента открытия. Не сам факт подключения
    // клиента к Field AP (живой тест 25.09 — простаивающий телефон блокировал
    // возврат 11 минут при прежней, по-соединению, модели).
    bool quiet = web_server_http_activity_quiet(WIFI_RETURN_ACTIVITY_QUIET_MS);
    if (!wifi_return_scan_allowed(entered_by_fallback, quiet)) {
        note_return_block("activity");
        return;
    }
    // AWF-2a (KNOWN_ISSUES): работа ПК-программы через TCP-мост — тоже работа с
    // платой. Н-2/Н-5.1 (release-gate 1.2.29): по обмену данными с клиентом, а не
    // по факту подключения — пропавший без FIN клиент при молчащем приборе держал
    // блок вечно (SO_SNDTIMEO клиента не закрывает; теперь его закрывает keepalive).
    if (tcp_bridge_client_active(WIFI_RETURN_BRIDGE_IDLE_MS)) {
        note_return_block("bridge");
        return;
    }

    char ssid[WIFI_SSID_MAX + 1] = {0};
    if (!load_saved_sta_ssid(ssid, sizeof(ssid))) {
        note_return_block("no_saved_ssid");
        return;
    }
    wifi_return_finish(entered_by_fallback, ssid);
}
