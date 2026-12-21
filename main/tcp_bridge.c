#include "atomspectra.h"
#include "shproto.h"
#include "acq_intent.h"      /* P1-a: cmd_is_device_reset() */
#include "tcp_reset_plan.h"   /* 1.2.39-t1: -rst без завершающего \0 */
#include "cmdlog_glue.h"      /* 1.2.39-t1: журнал команд */
#include "spectrogram.h"     /* #RST-TAIL: spectrogram_flush_tail() */
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/message_buffer.h"
#include <string.h>
#include <errno.h>

static const char *TAG = "tcp_bridge";

static _Atomic int s_client_fd = -1;
static uint32_t s_client_generation; // FD_LOCK; descriptors may be reused
static uint32_t s_client_usb; // FD_LOCK; fixed for the TCP connection
static _Atomic uint32_t s_published_generation;
static int s_server_fd = -1;

// Only tcp_rx_task releases an accepted fd. No generation change is
// possible between its recv and the last command dispatched from that recv.
static SemaphoreHandle_t s_fd_mutex = NULL;
#define FD_LOCK()   do { if (s_fd_mutex) xSemaphoreTake(s_fd_mutex, portMAX_DELAY); } while (0)
#define FD_UNLOCK() do { if (s_fd_mutex) xSemaphoreGive(s_fd_mutex); } while (0)

#define TX_RING_BYTES   (256 * 1024)
#define TX_CHUNK_BYTES  2048  // usb_rx_worker chunk size
#define TX_SNDTIMEO_MS  1000

typedef struct {
    uint32_t generation, session;
    uint8_t data[TX_CHUNK_BYTES];
} tcp_block_t;

static MessageBufferHandle_t s_tx_ring;
static StaticMessageBuffer_t s_tx_ring_struct;
static uint8_t *s_tx_ring_storage;
static tcp_block_t *s_producer, *s_consumer;
static _Atomic uint32_t s_client_io_ms, s_bridge_dropped;
static inline uint32_t now_ms32(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// The USB worker is the sole producer. Never touch sockets or wait for a
// network lock here. A concurrent close invalidates this generation's blocks.
static void usb_to_tcp_cb(const uint8_t *data, size_t len)
{
    uint32_t generation = s_published_generation;
    if (!generation) return;
    s_producer->generation = generation;
    s_producer->session = spectrum_usb_session();
    while (len) {
        size_t n = len > TX_CHUNK_BYTES ? TX_CHUNK_BYTES : len;
        memcpy(s_producer->data, data, n);
        size_t size = offsetof(tcp_block_t, data) + n;
        if (xMessageBufferSend(s_tx_ring, s_producer, size, 0) != size)
            s_bridge_dropped += (uint32_t)n;
        data += n;
        len -= n;
    }
}

// Ordinary task mutex only. A socket is never closed or reassigned during
// send. shutdown wakes the owner blocked in recv without releasing the fd.
static void tcp_send_block(const tcp_block_t *block, size_t n)
{
    size_t off = 0;
    uint32_t start = now_ms32();
    while (off < n) {
        FD_LOCK();
        int fd = s_client_fd;
        if (fd < 0 || block->generation != s_client_generation ||
            block->generation != s_published_generation) {
            FD_UNLOCK();
            return;
        }
        if (block->session != s_client_usb || block->session != spectrum_usb_session()) {
            s_published_generation = 0;
            shutdown(fd, SHUT_RDWR);
            FD_UNLOCK();
            return;
        }
        int w = send(fd, block->data + off, n - off, MSG_DONTWAIT);
        int error = errno;
        if (w > 0) {
            off += (size_t)w;
            s_client_io_ms = now_ms32();
            FD_UNLOCK();
            continue;
        }
        if (w < 0 && (error == EINTR || error == EWOULDBLOCK || error == EAGAIN)) {
            FD_UNLOCK();
            if (now_ms32() - start >= TX_SNDTIMEO_MS) {
                s_bridge_dropped += (uint32_t)(n - off);
                return;
            }
            vTaskDelay(1);
            continue;
        }
        s_published_generation = 0;
        shutdown(fd, SHUT_RDWR);
        FD_UNLOCK();
        return;
    }
}

static void tcp_tx_task(void *arg)
{
    while (1) {
        size_t bytes = xMessageBufferReceive(s_tx_ring, s_consumer, sizeof(*s_consumer),
                                             pdMS_TO_TICKS(200));
        if (bytes > offsetof(tcp_block_t, data))
            tcp_send_block(s_consumer, bytes - offsetof(tcp_block_t, data));
    }
}

// Retain the exact wire bytes, including the optional FF preamble.
// 4096 decoded bytes include command and both CRC bytes. Worst case
// every byte is escaped. The CDC driver chunks a single OUT under its mutex.
enum { PC_DECODED_MAX = 4096, PC_WIRE_MAX = 2 * PC_DECODED_MAX + 3 };
typedef struct {
    uint8_t decoded[PC_DECODED_MAX];
    uint8_t wire[PC_WIRE_MAX];
    shproto_struct decoder;
    size_t used;
    uint32_t session;
    bool passthrough;
} pc_command_t;
static pc_command_t *s_pc; // sole owner tcp_rx_task

static void tcp_command_reset(void)
{
    s_pc->used = 0;
    s_pc->passthrough = false;
    shproto_init(&s_pc->decoder, s_pc->decoded, sizeof(s_pc->decoded));
}

static int tcp_send_text_frame(void)
{
    shproto_struct *p = &s_pc->decoder;
    if (!p->ready || !p->len || p->cmd != CMD_TEXT)
        return usb_host_cdc_send_session(s_pc->wire, s_pc->used, s_pc->session);
    bool nul = p->data[p->len - 1] == 0;
    uint32_t seq = cmdlog_glue_record(3, (const char *)p->data, p->len - (nul ? 1 : 0), nul);
    bool reset = tcp_text_frame_is_reset(p->data, p->len, p->buf_size);
    if (reset) (void)spectrogram_flush_tail(1200);
    int rc = reset ? spectrum_reset_send_tcp(s_pc->wire, s_pc->used, s_pc->session)
                   : usb_host_cdc_send_session(s_pc->wire, s_pc->used, s_pc->session);
    cmdlog_glue_result(seq, rc == 0, rc);
    return rc;
}

static int tcp_forward_commands(const uint8_t *data, size_t n)
{
    if (s_pc->session != spectrum_usb_session()) return -1;
    shproto_struct *p = &s_pc->decoder;
    for (size_t i = 0; i < n;) {
        uint8_t b = data[i];
        if (b == SHPROTO_START) {
            // A new START cancels an unfinished frame, as in shproto.c.
            if (p->started) tcp_command_reset();
            s_pc->passthrough = false;
        } else if (!p->started) {
            if (s_pc->used) { // previous FF wasn't a preamble
                int rc = usb_host_cdc_send_session(s_pc->wire, s_pc->used, s_pc->session);
                if (rc) return rc;
                s_pc->used = 0;
            }
            if (!s_pc->passthrough && b == 0xff) {
                s_pc->wire[s_pc->used++] = b;
                ++i;
                continue;
            }
            size_t first = i++;
            if (b == SHPROTO_FINISH) s_pc->passthrough = false;
            while (i < n && data[i] != SHPROTO_START &&
                   (s_pc->passthrough || data[i] != 0xff)) {
                if (data[i++] == SHPROTO_FINISH) s_pc->passthrough = false;
            }
            int rc = usb_host_cdc_send_session(data + first, i - first, s_pc->session);
            if (rc) return rc;
            continue;
        }
        // The shared decoder silently truncates overlong frames. Reject
        // before a truncated prefix can validate as a command.
        if (s_pc->used == PC_WIRE_MAX ||
            (p->len == PC_DECODED_MAX && b != SHPROTO_FINISH)) return -1;
        s_pc->wire[s_pc->used++] = b;
        ++i;
        shproto_byte_received(p, b);
        if (!p->started) {
            int rc = tcp_send_text_frame();
            tcp_command_reset();
            if (rc) return rc;
        } else if (p->len && p->data[0] != CMD_TEXT) {
            // No text command: stream the remaining bytes without a size cap.
            int rc = usb_host_cdc_send_session(s_pc->wire, s_pc->used, s_pc->session);
            tcp_command_reset();
            if (rc) return rc;
            s_pc->passthrough = true;
        }
    }
    return 0;
}

static void tcp_rx_task(void *arg)
{
    // Гейт 1.2.29 (stack_min_free.tcp_rx = 508 Б после первого клиента): приёмный буфер
    // не на стеке, а в PSRAM — cdc_acm_host_data_tx_blocking копирует данные в свой буфер.
    enum { RX_BUF = 1024 };
    uint8_t *buf = NULL;
    while (!buf) {   // F-5: не удалять задачу при отказе — мост ПК→прибор умер бы молча
        buf = heap_caps_malloc(RX_BUF, MALLOC_CAP_SPIRAM);
        if (!buf) buf = malloc(RX_BUF);
        if (!buf) { ESP_LOGE(TAG, "rx buffer alloc failed, retry in 1 s"); vTaskDelay(pdMS_TO_TICKS(1000)); }
    }
    while (!s_pc) {
        s_pc = heap_caps_malloc(sizeof(*s_pc), MALLOC_CAP_SPIRAM);
        if (!s_pc) s_pc = malloc(sizeof(*s_pc));
        if (!s_pc) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    tcp_command_reset();
    uint32_t previous = 0;
    while (1) {
        FD_LOCK();
        int fd = s_client_fd;
        uint32_t generation = s_client_generation;
        uint32_t session = s_client_usb;
        FD_UNLOCK();
        if (generation != previous) {
            tcp_command_reset();
            s_pc->session = session;
            previous = generation;
        }
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        int n = recv(fd, buf, RX_BUF, 0);   // блокирующий recv — вне лока
        FD_LOCK();
        bool same_client = fd == s_client_fd && generation == s_client_generation;
        FD_UNLOCK();
        if (!same_client) continue;
        if (n <= 0 || generation != s_published_generation) {
            ESP_LOGI(TAG, "Client disconnected");
            FD_LOCK();
            if (s_client_fd == fd && generation == s_client_generation) {
                s_published_generation = 0;
                close(fd);
                s_client_fd = -1;
            }
            FD_UNLOCK();
            continue;
        }
        s_client_io_ms = now_ms32();
        // Прибором управляет внешнее приложение: шлюз не знает, запущен ли набор,
        // и сторож набора не должен перебивать его «Стоп» своим -sta.
        usb_host_cdc_acq_intent_external();
        int rc = tcp_forward_commands(buf, (size_t)n);
        if (rc) {
            ESP_LOGE(TAG, "TCP command forwarding failed (rc=%d), closing stream", rc);
            FD_LOCK();
            if (s_client_fd == fd && generation == s_client_generation) {
                s_published_generation = 0;
                close(fd);
                s_client_fd = -1;
            }
            FD_UNLOCK();
        }
    }
}

static void tcp_server_task(void *arg)
{
    s_server_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_server_fd < 0) {
        ESP_LOGE(TAG, "Socket create failed");
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    if (setsockopt(s_server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0)
        ESP_LOGW(TAG, "SO_REUSEADDR failed: errno=%d", errno);

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(TCP_BRIDGE_PORT),
        .sin_addr.s_addr = INADDR_ANY
    };
    if (bind(s_server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "Bind port %d failed", TCP_BRIDGE_PORT);
        close(s_server_fd);
        vTaskDelete(NULL);
        return;
    }
    if (listen(s_server_fd, 1) < 0) {
        ESP_LOGE(TAG, "Listen on port %d failed: errno=%d", TCP_BRIDGE_PORT, errno);
        close(s_server_fd);
        s_server_fd = -1;
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Listening on port %d", TCP_BRIDGE_PORT);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t clen = sizeof(client_addr);
        int fd = accept(s_server_fd, (struct sockaddr *)&client_addr, &clen);
        if (fd < 0) continue;

        FD_LOCK();
        bool busy = (s_client_fd >= 0);
        FD_UNLOCK();
        if (busy) {
            ESP_LOGW(TAG, "Rejecting second client");
            close(fd);
            continue;
        }

        int nodelay = 1;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay)) < 0)
            ESP_LOGW(TAG, "TCP_NODELAY failed: errno=%d", errno);

        // #TCP-1: ограничиваем блокировку send() в tcp_tx_task, чтобы застрявший
        // клиент не держал задачу бесконечно (после таймаута бросаем остаток).
        struct timeval snd_to = { .tv_sec = TX_SNDTIMEO_MS / 1000,
                                  .tv_usec = (TX_SNDTIMEO_MS % 1000) * 1000 };
        if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to)) < 0)
            ESP_LOGW(TAG, "SO_SNDTIMEO failed: errno=%d", errno);

        // Н-5.1 (release-gate 1.2.29): клиент, пропавший без FIN (ноутбук уснул,
        // ушёл из зоны), при молчащем приборе держал слот моста вечно — данных нет,
        // повторов нет. Keepalive закрывает его за ~KA_IDLE + KA_INTVL*KA_CNT с.
        int ka = 1, ka_idle = 30, ka_intvl = 10, ka_cnt = 3;
        if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &ka, sizeof(ka)) < 0 ||
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &ka_idle, sizeof(ka_idle)) < 0 ||
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &ka_intvl, sizeof(ka_intvl)) < 0 ||
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &ka_cnt, sizeof(ka_cnt)) < 0)
            ESP_LOGW(TAG, "TCP keepalive setup failed: errno=%d", errno);
        s_client_io_ms = now_ms32();

        // The producer and consumer may still own blocks from the previous
        // generation. Do not reset their queue from the listener.
        FD_LOCK();
        if (++s_client_generation == 0) ++s_client_generation;
        s_client_usb = spectrum_usb_session();
        s_client_fd = fd;
        s_published_generation = s_client_generation;
        FD_UNLOCK();
        ESP_LOGI(TAG, "Client connected from %s", inet_ntoa(client_addr.sin_addr));
    }
}

void tcp_bridge_init(void)
{
    s_fd_mutex = xSemaphoreCreateMutex();

    // Reserve both endpoints before exposing the callback. A smaller
    // queue is preferable to sending directly from the USB worker.
    size_t capacity = TX_RING_BYTES;
    s_tx_ring_storage = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_tx_ring_storage) {
        capacity = 4 * sizeof(tcp_block_t);
        s_tx_ring_storage = malloc(capacity);
    }
    s_producer = malloc(sizeof(*s_producer));
    s_consumer = malloc(sizeof(*s_consumer));
    if (s_tx_ring_storage)
        s_tx_ring = xMessageBufferCreateStatic(capacity, s_tx_ring_storage, &s_tx_ring_struct);
    if (!s_fd_mutex || !s_tx_ring || !s_producer || !s_consumer) {
        ESP_LOGE(TAG, "TCP bridge unavailable: queue allocation failed");
        free(s_tx_ring_storage);
        free(s_producer);
        free(s_consumer);
        return;
    }
    ESP_LOGI(TAG, "TX queue %u bytes", (unsigned)capacity);

    usb_host_cdc_set_raw_rx_cb(usb_to_tcp_cb);
    // #TCP-2: пинимся на core 1. USB-задачи запинены на core 0 (usb_host_cdc.c:
    // usb_lib prio 7, usb_conn prio 2, cdc driver prio 8 — после #FW-8 CDC выше
    // tcp_tx(6), прямое вытеснение приёмника невозможно). Привязку сети к core 1
    // держим: USB-приём на core 0 не делит ядро с сетевыми burst'ами вовсе
    // (кэш/критические секции LWIP), независимо от раскладки приоритетов.
    xTaskCreatePinnedToCore(tcp_server_task, "tcp_srv", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(tcp_tx_task,     "tcp_tx",  4096, NULL, 6, NULL, 1);
    // 5120: запас на Сброс от клиента (spectrum_reset → запись метки во флеш + лог); эта ветка
    // не измерена (нужен Сброс спектра через мост); стек без приёмного буфера (см. tcp_rx_task).
    xTaskCreatePinnedToCore(tcp_rx_task,     "tcp_rx",  5120, NULL, 5, NULL, 1);
    ESP_LOGI(TAG, "TCP bridge initialized, port %d (net tasks pinned core 1)", TCP_BRIDGE_PORT);
}

bool tcp_bridge_client_connected(void)
{
    return s_client_fd >= 0;
}

// Н-2/Н-5.1: клиент подключён И обменивался данными (send/recv) не дольше
// max_idle_ms назад — «работа ПК-программы с платой» для возврата из полевой AP.
bool tcp_bridge_client_active(uint32_t max_idle_ms)
{
    if (s_client_fd < 0) return false;
    return (uint32_t)(now_ms32() - s_client_io_ms) <= max_idle_ms;   // uint32: перенос безопасен
}

uint32_t tcp_bridge_dropped_bytes(void)
{
    return s_bridge_dropped;
}
