#define _GNU_SOURCE
#include "boot_journal.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---------- shared NVS model ---------- */
typedef struct {
    unsigned char blob[4096];
    size_t  len;
    int     fail_reads;    /* remaining nvs_get_blob / nvs_open(RO) failures  */
    int     fail_open_ro;  /* remaining nvs_open(READONLY) failures          */
    int     fail_sets;     /* remaining nvs_set_blob failures                */
    int     sets_ok;
    int     json_boots, json_entries, json_first;
    long long json_total;
} shm_t;
static shm_t *S;

/* ---------- test globals ---------- */
static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static int64_t now_us;
static void (*task_fn)(void *);
static int ticks_left;
static jmp_buf jb;

/* ---------- esp_system ---------- */
esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_POWERON; }

/* ---------- esp_timer ---------- */
int64_t esp_timer_get_time(void) { return now_us; }
int esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *h)
{ (void)a; *h = (void *)1; return 0; }
int esp_timer_start_periodic(esp_timer_handle_t h, uint64_t p)
{ (void)h; (void)p; return 0; }
int esp_timer_delete(esp_timer_handle_t h) { (void)h; return 0; }

/* ---------- nvs ---------- */
int nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h)
{
    (void)ns;
    if (mode == NVS_READONLY) {
        if (S->fail_open_ro > 0) { S->fail_open_ro--; return 0x1105; }
        if (S->len == 0) return ESP_ERR_NVS_NOT_FOUND;
    }
    *h = 1;
    return ESP_OK;
}

int nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h; (void)key;
    if (S->fail_reads > 0) { S->fail_reads--; return 0x1105; }
    if (S->len == 0) { if (len) *len = 0; return ESP_ERR_NVS_NOT_FOUND; }
    if (out == NULL) { *len = S->len; return ESP_OK; }
    memcpy(out, S->blob, S->len);
    *len = S->len;
    return ESP_OK;
}

int nvs_set_blob(nvs_handle_t h, const char *key, const void *data, size_t len)
{
    (void)h; (void)key;
    if (S->fail_sets > 0) { S->fail_sets--; return 0x1105; }
    memcpy(S->blob, data, len);
    S->len = len;
    S->sets_ok++;
    return ESP_OK;
}

int  nvs_commit(nvs_handle_t h)  { (void)h; return ESP_OK; }
void nvs_close(nvs_handle_t h)   { (void)h; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }

/* ---------- freertos ---------- */
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, uint32_t stack,
                       void *param, int prio, TaskHandle_t *handle)
{
    (void)name; (void)stack; (void)param; (void)prio;
    task_fn = fn;
    *handle = (void *)1;
    return 1;
}

void xTaskNotifyGive(TaskHandle_t h) { (void)h; }

uint32_t ulTaskNotifyTake(int block, uint32_t timeout)
{
    (void)block; (void)timeout;
    if (ticks_left == 0) longjmp(jb, 1);
    ticks_left--;
    now_us += 30000000LL;   /* 30 s per tick */
    return 1;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)1; }
int xSemaphoreTake(SemaphoreHandle_t s, uint32_t t) { (void)s; (void)t; return 1; }
int xSemaphoreGive(SemaphoreHandle_t s) { (void)s; return 1; }

/* ---------- helpers ---------- */
static void run_ticks(int n)
{
    ticks_left = n;
    if (setjmp(jb) == 0)
        task_fn(NULL);
    /* longjmp lands here */
}

static long long parse_after(const char *json, const char *key)
{
    char pat[64];
    int plen = snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = memmem(json, strlen(json), pat, (size_t)plen);
    if (!p) return -1;
    p += (size_t)plen;
    while (*p == ' ' || *p == '\t') p++;
    return atoll(p);
}

static int count_occ(const char *hay, const char *needle)
{
    int c = 0;
    size_t nl = strlen(needle);
    const char *p = hay;
    while ((p = strstr(p, needle)) != NULL) { c++; p += nl; }
    return c;
}

static void boot(int ticks)
{
    pid_t pid = fork();
    if (pid == 0) {
        /* child: fresh statics via fork, shared NVS via mmap */
        now_us = 1000000;
        task_fn = NULL;
        ticks_left = 0;

        boot_journal_init("1.2.43");
        if (ticks) run_ticks(ticks);

        char js[8192];
        int n = boot_journal_json(js, sizeof js);
        if (n < 0) _exit(3);

        S->json_boots  = (int)parse_after(js, "boots");
        S->json_total  = parse_after(js, "total_s");
        S->json_entries = count_occ(js, "{\"boot\":");
        const char *p = strstr(js, "{\"boot\":");
        if (p) {
            p += 8; /* strlen("{\"boot\":") */
            while (*p == ' ' || *p == '\t') p++;
            S->json_first = (int)atoll(p);
        }
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void reset_nvs(void) { memset(S, 0, sizeof *S); }

/* ---------- test cases ---------- */
int main(void)
{
    S = mmap(NULL, sizeof *S, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (S == MAP_FAILED) { perror("mmap"); return 1; }

    /* case 1: single boot, 0 ticks */
    printf("case 1: single boot, 0 ticks\n");
    reset_nvs();
    boot(0);
    CHECK(S->json_boots == 1);
    CHECK(S->json_entries == 1);
    CHECK(S->json_first == 1);

    /* case 2: two boots */
    printf("case 2: two boots\n");
    reset_nvs();
    boot(0);
    boot(0);
    CHECK(S->json_boots == 2);
    CHECK(S->json_entries == 2);
    CHECK(S->json_first == 2);

    /* case 3: 32 boots (ring boundary) */
    printf("case 3: 32 boots\n");
    reset_nvs();
    for (int i = 0; i < 32; i++) boot(0);
    CHECK(S->json_boots == 32);
    CHECK(S->json_entries == 32);
    CHECK(S->json_first == 32);

    /* case 4: 33 boots (one wrap) */
    printf("case 4: 33 boots\n");
    reset_nvs();
    for (int i = 0; i < 33; i++) boot(0);
    CHECK(S->json_boots == 33);
    CHECK(S->json_entries == 32);
    CHECK(S->json_first == 33);

    /* case 5: accumulated time across boots */
    printf("case 5: accumulated time\n");
    reset_nvs();
    boot(20);
    boot(20);
    CHECK(S->json_total >= 900 && S->json_total <= 1202);   /* 331 s saved (300 s save period) + 601 s */
    CHECK(S->json_boots == 2);

    /* case 6: failed initial save retried on next tick */
    printf("case 6: failed save retried\n");
    reset_nvs();
    boot(0);
    S->fail_sets = 1;
    boot(2);
    boot(0);
    CHECK(S->json_boots == 3);
    CHECK(S->json_entries == 3);

    /* case 7: saves keep failing across multiple ticks */
    printf("case 7: persistent save failures\n");
    reset_nvs();
    boot(0);
    S->fail_sets = 4;
    boot(8);
    CHECK(S->fail_sets == 0);
    boot(0);
    CHECK(S->json_boots == 3);

    /* case 8: read error must not wipe the journal */
    printf("case 8: read error preserves journal\n");
    reset_nvs();
    for (int i = 0; i < 5; i++) boot(0);
    unsigned char saved[4096];
    size_t saved_len;
    memcpy(saved, S->blob, S->len);
    saved_len = S->len;
    S->fail_reads = 1000000;
    boot(12);
    CHECK(S->len == saved_len);
    CHECK(memcmp(S->blob, saved, saved_len) == 0);
    S->fail_reads = 0;
    boot(0);
    CHECK(S->json_boots == 6);
    CHECK(S->json_entries == 6);

    /* case 9: nvs_open(RO) error behaves like read error */
    printf("case 9: open-RO error preserves journal\n");
    reset_nvs();
    for (int i = 0; i < 5; i++) boot(0);
    memcpy(saved, S->blob, S->len);
    saved_len = S->len;
    S->fail_open_ro = 1000000;
    boot(12);
    CHECK(S->len == saved_len);
    CHECK(memcmp(S->blob, saved, saved_len) == 0);
    S->fail_open_ro = 0;
    boot(0);
    CHECK(S->json_boots == 6);
    CHECK(S->json_entries == 6);

    /* case 10: single transient read error, then recovery */
    printf("case 10: transient read error\n");
    reset_nvs();
    for (int i = 0; i < 5; i++) boot(0);
    S->fail_reads = 1;
    boot(3);
    CHECK(S->json_boots == 6);
    CHECK(S->json_entries == 6);
    boot(0);
    CHECK(S->json_boots == 7);

    munmap(S, sizeof *S);

    if (g_fail == 0) {
        printf("ALL PASSED\n");
        return 0;
    }
    printf("%d CHECK(S) FAILED\n", g_fail);
    return 1;
}
