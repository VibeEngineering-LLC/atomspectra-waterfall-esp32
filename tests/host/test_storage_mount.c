#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ---------- ESP stubs ---------- */

typedef int esp_err_t;
#define ESP_OK              0
#define ESP_FAIL           (-1)
#define ESP_ERR_NO_MEM    0x101
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105

__attribute__((unused))
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }

#define ESP_LOGE(tag, ...) do { (void)(tag); printf("  E "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); printf("  W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGI(tag, ...) do { (void)(tag); printf("  I "); printf(__VA_ARGS__); printf("\n"); } while (0)

__attribute__((unused)) static const char *TAG = "spectrum";
#define STORAGE_PATH "/storage"

__attribute__((unused)) static bool s_fs_formatted;

typedef struct {
    const char *base_path;
    const char *partition_label;
    bool format_if_mount_failed;
} esp_vfs_littlefs_conf_t;

typedef struct { size_t size; } esp_partition_t;
#define ESP_PARTITION_TYPE_DATA   1
#define ESP_PARTITION_SUBTYPE_ANY 0xff

#define pdMS_TO_TICKS(x) (x)
__attribute__((unused)) static void vTaskDelay(int t) { (void)t; }

/* ---------- Simulated flash ---------- */

__attribute__((unused)) static uint8_t flash[8192];
__attribute__((unused)) static bool fs_valid;
__attribute__((unused)) static int mount_fail_n;
__attribute__((unused)) static int mount_fail_code;
__attribute__((unused)) static int n_mount;
__attribute__((unused)) static int n_format;
__attribute__((unused)) static bool read_error;
__attribute__((unused)) static bool no_partition;

__attribute__((unused))
static esp_err_t esp_vfs_littlefs_register(const esp_vfs_littlefs_conf_t *c)
{
    n_mount++;
    if (c->format_if_mount_failed) {
        printf("  [vfs] format_if_mount_failed requested\n");
        n_format++;
    }
    if (mount_fail_n > 0) {
        mount_fail_n--;
        return mount_fail_code;
    }
    return fs_valid ? ESP_OK : ESP_FAIL;
}

__attribute__((unused))
static esp_err_t esp_littlefs_format(const char *label)
{
    (void)label;
    n_format++;
    fs_valid = true;
    mount_fail_n = 0;
    memset(flash, 0xFF, sizeof flash);
    memcpy(flash + 8, "littlefs", 8);
    memcpy(flash + 4096 + 8, "littlefs", 8);
    return ESP_OK;
}

__attribute__((unused)) static esp_partition_t s_part = {.size=sizeof flash};

__attribute__((unused))
static const esp_partition_t *esp_partition_find_first(int t, int s, const char *l)
{
    (void)t; (void)s; (void)l;
    if (no_partition) return NULL;
    return &s_part;
}

__attribute__((unused))
static esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    (void)p;
    if (read_error) return ESP_FAIL;
    if (off + n > sizeof flash) return ESP_FAIL;
    memcpy(dst, flash + off, n);
    return ESP_OK;
}

/* ---------- Firmware code under test ---------- */

#if __has_include("storage_mount_plan.h")
#include "storage_mount_plan.h"
#endif

#include "fn_storage_mount.inc"   /* provides: static esp_err_t storage_mount(void) */

/* ---------- Test harness ---------- */

static int g_fail = 0;

#define CHECK(c) do { \
    if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } \
} while (0)

static void setup(void)
{
    memset(flash, 0xFF, sizeof flash);
    fs_valid = false;
    mount_fail_n = 0;
    mount_fail_code = ESP_FAIL;
    n_mount = 0;
    n_format = 0;
    read_error = false;
    no_partition = false;
    s_fs_formatted = false;
}

/* Place the "littlefs" magic at block 4096*blk, offset 8. */
static void put_sig(int block)
{
    memcpy(flash + 4096 * block + 8, "littlefs", 8);
}

/* ---------- Test cases ---------- */

static void case_a_blank_chip(void)
{
    printf("case a: blank chip\n");
    setup();
    esp_err_t r = storage_mount();
    CHECK(r == ESP_OK);
    CHECK(n_format == 1);
    CHECK(s_fs_formatted);
}

static void case_b_foreign_data(void)
{
    printf("case b: foreign data without signature\n");
    setup();
    for (size_t i = 0; i < sizeof flash; i++) flash[i] = (uint8_t)(i * 31);
    esp_err_t r = storage_mount();
    CHECK(r != ESP_OK);
    CHECK(n_format == 0);
    CHECK(!s_fs_formatted);
}

static void case_c_healthy(void)
{
    printf("case c: healthy filesystem\n");
    setup();
    put_sig(0);
    put_sig(1);
    fs_valid = true;
    esp_err_t r = storage_mount();
    CHECK(r == ESP_OK);
    CHECK(n_format == 0);
    CHECK(n_mount == 1);
    CHECK(!s_fs_formatted);
}

static void case_d_damaged_both_sigs(void)
{
    printf("case d: damaged, both signatures present\n");
    setup();
    put_sig(0);
    put_sig(1);
    fs_valid = false;
    esp_err_t r = storage_mount();
    CHECK(r != ESP_OK);
    CHECK(n_format == 0);
    CHECK(!s_fs_formatted);
}

static void case_e_sig_block0_only(void)
{
    printf("case e: signature only in block 0\n");
    setup();
    put_sig(0);
    /* block 1 stays 0xFF (no sig) */
    fs_valid = false;
    esp_err_t r = storage_mount();
    CHECK(r != ESP_OK);
    CHECK(n_format == 0);
    CHECK(!s_fs_formatted);
}

static void case_f_sig_block1_only(void)
{
    printf("case f: signature only in block 1\n");
    setup();
    put_sig(1);
    /* block 0 stays 0xFF (no sig) */
    fs_valid = false;
    esp_err_t r = storage_mount();
    CHECK(r != ESP_OK);
    CHECK(n_format == 0);
    CHECK(!s_fs_formatted);
}

static void case_g_temporary_failure(void)
{
    printf("case g: temporary mount failure, retry succeeds\n");
    setup();
    put_sig(0);
    put_sig(1);
    fs_valid = true;
    mount_fail_n = 1;
    mount_fail_code = ESP_ERR_NO_MEM;
    esp_err_t r = storage_mount();
    CHECK(r == ESP_OK);
    CHECK(n_format == 0);
}

static void case_h_flash_read_error(void)
{
    printf("case h: flash read error\n");
    setup();
    fs_valid = false;
    read_error = true;
    esp_err_t r = storage_mount();
    CHECK(r != ESP_OK);
    CHECK(n_format == 0);
}

static void case_i_no_partition(void)
{
    printf("case i: no partition found\n");
    setup();
    no_partition = true;
    fs_valid = false;
    mount_fail_n = 100;
    mount_fail_code = ESP_ERR_NOT_FOUND;
    esp_err_t r = storage_mount();
    CHECK(r != ESP_OK);
    CHECK(n_format == 0);
}

/* ---------- main ---------- */

int main(void)
{
    case_a_blank_chip();
    case_b_foreign_data();
    case_c_healthy();
    case_d_damaged_both_sigs();
    case_e_sig_block0_only();
    case_f_sig_block1_only();
    case_g_temporary_failure();
    case_h_flash_read_error();
    case_i_no_partition();

    if (g_fail == 0) {
        printf("ALL PASSED\n");
        return 0;
    }
    printf("%d CHECK(S) FAILED\n", g_fail);
    return 1;
}
