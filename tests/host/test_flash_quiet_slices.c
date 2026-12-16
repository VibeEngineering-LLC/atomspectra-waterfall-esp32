#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "flash_quiet_math.h"
#include "flash_quiet_slices_plan.h"

static int g_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while(0)

typedef struct {
    int64_t now_us;
    int64_t commit_us;
    int64_t period_us;
    int64_t next_commit_us;
    bool    usb;
    int64_t write_cost_us;
    size_t  written;
    int     writes_outside;
} sim_t;

static void sim_advance_to(sim_t *s, int64_t t)
{
    while (s->period_us > 0 && s->next_commit_us <= t) {
        s->commit_us = s->next_commit_us;
        s->next_commit_us += s->period_us;
    }
    s->now_us = t;
}

static bool sim_can_write(sim_t *s)
{
    return flash_quiet_calc_can_write(s->commit_us, s->now_us,
                                      FLASH_QUIET_BUDGET_MS, s->usb,
                                      FLASH_QUIET_SLICE_GUARD_US);
}

static void cb_wait_quiet(void *c)
{
    sim_t *s = (sim_t *)c;
    if (sim_can_write(s)) return;
    for (int i = 0; i < FLASH_QUIET_FORCE_IDLE_ROUNDS; i++) {
        if (sim_can_write(s)) return;
        int64_t t = s->now_us + 1500000;
        if (s->period_us > 0 && s->next_commit_us <= t)
            t = s->next_commit_us;
        sim_advance_to(s, t);
        if (sim_can_write(s)) return;
    }
}

static bool cb_lock(void *c)
{
    (void)c;
    return true;
}

static void cb_unlock(void *c)
{
    (void)c;
}

static bool cb_can_start(void *c)
{
    sim_t *s = (sim_t *)c;
    return flash_quiet_calc_can_start_slice(s->commit_us, s->now_us,
                                            FLASH_QUIET_BUDGET_MS, s->usb);
}

static size_t cb_write(void *c, const uint8_t *data, size_t n)
{
    sim_t *s = (sim_t *)c;
    (void)data;
    if (!flash_quiet_calc_can_start_slice(s->commit_us, s->now_us,
                                          FLASH_QUIET_BUDGET_MS, s->usb))
        s->writes_outside++;
    s->written += n;
    sim_advance_to(s, s->now_us + s->write_cost_us);
    return n;
}

static uint8_t g_buf[16464];

static void sim_reset(sim_t *s)
{
    memset(s, 0, sizeof(*s));
}

static flash_quiet_slices_ops_t make_ops(void)
{
    flash_quiet_slices_ops_t ops;
    ops.wait_quiet = cb_wait_quiet;
    ops.lock       = cb_lock;
    ops.unlock     = cb_unlock;
    ops.can_start  = cb_can_start;
    ops.write      = cb_write;
    return ops;
}

static void test_silent_usb_row(void)
{
    printf("test_silent_usb_row\n");
    sim_t s;
    sim_reset(&s);
    s.usb          = true;
    s.commit_us    = 1000000;
    s.period_us    = 0;
    s.now_us       = 13000000;
    s.write_cost_us = 20000;

    flash_quiet_slices_ops_t ops = make_ops();
    bool ok = flash_quiet_slices_write(&ops, &s, g_buf, 16464, 4096);
    int64_t elapsed = s.now_us - 13000000;

    CHECK(ok);
    CHECK(s.written == 16464);
    CHECK(elapsed < 5000000);
    printf("  elapsed: %lld ms\n", (long long)(elapsed / 1000));
}

static void test_silent_usb_open(void)
{
    printf("test_silent_usb_open\n");
    sim_t s;
    sim_reset(&s);
    s.usb           = true;
    s.commit_us     = 1000000;
    s.period_us     = 0;
    s.now_us        = 13000000;
    s.write_cost_us = 20000;

    flash_quiet_slices_ops_t ops = make_ops();
    bool ok1 = flash_quiet_slices_write(&ops, &s, g_buf, 32, 4096);
    bool ok2 = flash_quiet_slices_write(&ops, &s, g_buf, 226, 4096);
    bool ok3 = flash_quiet_slices_write(&ops, &s, g_buf, 96, 4096);
    bool ok4 = flash_quiet_slices_write(&ops, &s, g_buf, 4, 4096);

    int64_t elapsed = s.now_us - 13000000;

    CHECK(ok1);
    CHECK(ok2);
    CHECK(ok3);
    CHECK(ok4);
    CHECK(elapsed < 5000000);
    printf("  elapsed: %lld ms\n", (long long)(elapsed / 1000));
}

static void test_live_1hz_row(void)
{
    printf("test_live_1hz_row\n");
    sim_t s;
    sim_reset(&s);
    s.usb           = true;
    s.commit_us     = 1000000;
    s.period_us     = 1000000;
    s.next_commit_us = 2000000;
    s.now_us        = 1050000;
    s.write_cost_us = 20000;

    flash_quiet_slices_ops_t ops = make_ops();
    bool ok = flash_quiet_slices_write(&ops, &s, g_buf, 16464, 4096);
    int64_t elapsed = s.now_us - 1050000;

    CHECK(ok);
    CHECK(s.written == 16464);
    CHECK(s.writes_outside == 0);
    CHECK(elapsed < 12000000);
    printf("  elapsed: %lld ms\n", (long long)(elapsed / 1000));
}

static void test_live_2s_row(void)
{
    printf("test_live_2s_row\n");
    sim_t s;
    sim_reset(&s);
    s.usb           = true;
    s.commit_us     = 1000000;
    s.period_us     = 2000000;
    s.next_commit_us = 3000000;
    s.now_us        = 1050000;
    s.write_cost_us = 20000;

    flash_quiet_slices_ops_t ops = make_ops();
    bool ok = flash_quiet_slices_write(&ops, &s, g_buf, 16464, 4096);
    int64_t elapsed = s.now_us - 1050000;

    CHECK(ok);
    CHECK(s.written == 16464);
    CHECK(s.writes_outside == 0);
    printf("  elapsed: %lld ms\n", (long long)(elapsed / 1000));
}

static void test_offline_row(void)
{
    printf("test_offline_row\n");
    sim_t s;
    sim_reset(&s);
    s.usb           = false;
    s.commit_us     = 0;
    s.period_us     = 0;
    s.now_us        = 5000000;
    s.write_cost_us = 20000;

    flash_quiet_slices_ops_t ops = make_ops();
    bool ok = flash_quiet_slices_write(&ops, &s, g_buf, 16464, 4096);
    int64_t elapsed = s.now_us - 5000000;

    CHECK(ok);
    CHECK(s.written == 16464);
    CHECK(elapsed < 1000000);
    printf("  elapsed: %lld ms\n", (long long)(elapsed / 1000));
}

static void test_math_live_boundary(void)
{
    printf("test_math_live_boundary\n");
    CHECK(flash_quiet_calc_remaining_us(1000000, 1000000 + 400000,
                                        FLASH_QUIET_BUDGET_MS, true) == 0);
    CHECK(flash_quiet_calc_remaining_us(1000000, 1000000 + 100000,
                                        FLASH_QUIET_BUDGET_MS, true) == 200000);
    CHECK(flash_quiet_calc_remaining_us(0, 5000000,
                                        FLASH_QUIET_BUDGET_MS, true) == 0);
    /* round limit covers the forced-slice path: 5 slices x (4 idle + 1 forced) rounds */
    CHECK(flash_quiet_calc_max_rounds(16464, 4096) >= 5 * (FLASH_QUIET_FORCE_IDLE_ROUNDS + 1));
}

int main(void)
{
    test_silent_usb_row();
    test_silent_usb_open();
    test_live_1hz_row();
    test_live_2s_row();
    test_offline_row();
    test_math_live_boundary();

    if (g_fail == 0) {
        printf("flash_quiet_slices: ALL PASSED\n");
        return 0;
    }
    printf("flash_quiet_slices: %d FAILED\n", g_fail);
    return 1;
}
