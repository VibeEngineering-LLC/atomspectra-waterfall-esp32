#include "wf_write_plan.h"
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s %s:%d: %s\n", __func__, __FILE__, __LINE__, #c); fails++; } } while(0)

static void test_fsync_monotonic(void)
{
    int64_t last = 100000000;
    CHECK(!wf_fsync_due(last + 59999999, last));
    CHECK(wf_fsync_due(last + 60000000, last));
    CHECK(wf_fsync_due(last + 3600000000, last));
}

static void test_fin_fsync_code(void)
{
    uint32_t bits = wf_fin_err_bits(0, 0, -1, 0, true, 1000, 1000);
    CHECK(bits == WF_FIN_FSYNC);
    CHECK(!wf_fin_ok(bits));
    CHECK(wf_fin_err_bits(0, 0, 0, 0, true, 1000, 1000) == 0);
    CHECK(wf_fin_ok(0));
}

static void test_fin_size_and_codes(void)
{
    CHECK(wf_fin_err_bits(0, -1, 0, 0, true, 1000, 1000) == WF_FIN_FFLUSH);
    CHECK(wf_fin_err_bits(0, 0, 0, -1, true, 1000, 1000) == WF_FIN_FCLOSE);
    CHECK(wf_fin_err_bits(0, 0, 0, 0, true, 999, 1000) == WF_FIN_SIZE);
    CHECK(wf_fin_err_bits(0, 0, 0, 0, false, 1000, 1000) == WF_FIN_SIZE);
    uint32_t rb = wf_fin_err_bits(WF_FIN_ROW_WRITE, 0, 0, 0, true, 1000, 1000);
    CHECK(rb & WF_FIN_ROW_WRITE);
    CHECK(wf_fin_ok(WF_FIN_ROW_WRITE));
    CHECK(wf_rows_from_size(36872u + 3u * 16410u + 100u, 36872u, 16410u) == 3);
    CHECK(wf_rows_from_size(100, 36872, 16410) == 0);
}

static void test_open_backoff(void)
{
    wf_open_backoff_t b = {0, 0};
    int tries = 0;
    for (int64_t t_us = 0; t_us < 60000000; t_us += 100000) {
        if (wf_open_may_try(&b, t_us)) {
            tries++;
            wf_open_result(&b, false, t_us);
        }
    }
    CHECK(tries <= 6);
    CHECK(tries >= 5);
    wf_open_result(&b, true, 60000000);
    CHECK(wf_open_may_try(&b, 60000000));
    CHECK(b.fails == 0);
}

typedef struct {
    int fail_at;
    char logbuf[64];
    size_t log_len;
    uint32_t committed;
} open_ctx_t;

static bool ocb_write_header(void *v)
{
    open_ctx_t *c = (open_ctx_t *)v;
    c->logbuf[c->log_len++] = 'H';
    c->logbuf[c->log_len] = '\0';
    return c->fail_at != 1;
}

static bool ocb_write_baseline(void *v)
{
    open_ctx_t *c = (open_ctx_t *)v;
    c->logbuf[c->log_len++] = 'B';
    c->logbuf[c->log_len] = '\0';
    return c->fail_at != 2;
}

static bool ocb_flush(void *v)
{
    open_ctx_t *c = (open_ctx_t *)v;
    c->logbuf[c->log_len++] = 'F';
    c->logbuf[c->log_len] = '\0';
    return c->fail_at != 3;
}

static void ocb_commit(void *v, uint32_t seg_seq)
{
    open_ctx_t *c = (open_ctx_t *)v;
    c->logbuf[c->log_len++] = 'C';
    c->logbuf[c->log_len] = '\0';
    c->committed = seg_seq;
}

static void ocb_abort_open(void *v)
{
    open_ctx_t *c = (open_ctx_t *)v;
    c->logbuf[c->log_len++] = 'A';
    c->logbuf[c->log_len] = '\0';
}

static void test_open_order(void)
{
    wf_open_ops_t ops;
    ops.write_header   = ocb_write_header;
    ops.write_baseline = ocb_write_baseline;
    ops.flush          = ocb_flush;
    ops.commit         = ocb_commit;
    ops.abort_open     = ocb_abort_open;

    /* fail_at=0: all succeed */
    {
        open_ctx_t ctx = {0, {0}, 0, 0};
        uint32_t seq = 10;
        CHECK(wf_seg_open_run(&ops, &ctx, &seq));
        CHECK(seq == 11);
        CHECK(strcmp(ctx.logbuf, "HBFC") == 0);
        CHECK(ctx.committed == 11);
    }
    /* fail_at=2: baseline fails */
    {
        open_ctx_t ctx = {2, {0}, 0, 0};
        uint32_t seq = 10;
        CHECK(!wf_seg_open_run(&ops, &ctx, &seq));
        CHECK(seq == 10);
        CHECK(strcmp(ctx.logbuf, "HBA") == 0);
    }
    /* fail_at=1: header fails */
    {
        open_ctx_t ctx = {1, {0}, 0, 0};
        uint32_t seq = 10;
        CHECK(!wf_seg_open_run(&ops, &ctx, &seq));
        CHECK(seq == 10);
        CHECK(strcmp(ctx.logbuf, "HA") == 0);
    }
    /* fail_at=3: flush fails */
    {
        open_ctx_t ctx = {3, {0}, 0, 0};
        uint32_t seq = 10;
        CHECK(!wf_seg_open_run(&ops, &ctx, &seq));
        CHECK(seq == 10);
        CHECK(strcmp(ctx.logbuf, "HBFA") == 0);
    }
}

static void test_sat_clip(void)
{
    uint16_t ch = 0;
    uint32_t lost = 0;
    CHECK(wf_row_delta_sat(70000, 0, false, &ch, &lost) == 65535);
    CHECK(ch == 1);
    CHECK(lost == 4465);
    CHECK(wf_row_delta_sat(100, 200, false, &ch, &lost) == 0);
    CHECK(wf_row_delta_sat(100, 200, true, &ch, &lost) == 100);
    CHECK(wf_row_delta_sat(65535, 0, false, &ch, &lost) == 65535);
    CHECK(ch == 1);
}

static void test_sat_saturates(void)
{
    uint16_t ch = 0;
    uint32_t lost = UINT32_MAX - 10;
    (void)wf_row_delta_sat(65535u + 100u, 0, false, &ch, &lost);
    CHECK(lost == UINT32_MAX);
}

static void test_no_zero_row(void)
{
    uint16_t row[8] = {0};
    CHECK(wf_row_skip_zero(false, row, 8));
    CHECK(!wf_row_skip_zero(true, row, 8));
    row[7] = 1;
    CHECK(!wf_row_skip_zero(false, row, 8));
}

static void test_params_changed(void)
{
    double a[5] = {1.0, 2.0, 3.0, 0.0, 0.0};
    double b[5];
    memcpy(b, a, sizeof(b));
    CHECK(!wf_seg_params_changed(180, 180, true, a, true, b, 5));
    CHECK(wf_seg_params_changed(180, 60, true, a, true, b, 5));
    b[1] = 2.5;
    CHECK(wf_seg_params_changed(180, 180, true, a, true, b, 5));
    CHECK(wf_seg_params_changed(180, 180, false, a, true, b, 5));
    CHECK(!wf_seg_params_changed(180, 180, false, a, false, b, 5));
}

static void test_row_epoch(void)
{
    CHECK(wf_row_is_current(5, 5));
    CHECK(!wf_row_is_current(5, 6));
}

static void test_status_buf(void)
{
    char big[2048];
    int n = snprintf(big, sizeof(big),
        "{\"recording\":%s,\"persist\":%s,\"flash_full\":%s,\"ready\":%s,"
        "\"interval_sec\":%u,\"ring_capacity\":%u,\"ring_count\":%u,"
        "\"total_rows\":%u,\"flash_rows\":%u,\"seg_count\":%u,"
        "\"seg_lost\":%u,\"seg_evicted\":%u,\"seg_dropped\":%u,"
        "\"started_at\":%ld,\"elapsed_sec\":%u,\"status_ver\":%u,"
        "\"rec_session\":%u,\"row_seq_next\":%u,\"rows_lost\":%u,"
        "\"seg_open_fail\":%u,\"fin_err\":%u,\"sat_rows\":%u,"
        "\"sat_lost\":%u,\"tail_lost\":%u,\"resync_no_row\":%u,"
        "\"seg_evicted_delivered\":%u,\"cleared_segs\":%u}",
        "false", "false", "false", "false",
        4294967295u, 4294967295u, 4294967295u, 4294967295u,
        4294967295u, 4294967295u, 4294967295u, 4294967295u,
        4294967295u, -2147483647L,
        4294967295u, 4294967295u, 4294967295u, 4294967295u,
        4294967295u, 4294967295u, 4294967295u, 4294967295u,
        4294967295u, 4294967295u, 4294967295u, 4294967295u,
        4294967295u);
    CHECK(n > 448);
    CHECK(n < WF_STATUS_BUF);
}

int main(void)
{
    test_fsync_monotonic();
    test_fin_fsync_code();
    test_fin_size_and_codes();
    test_open_backoff();
    test_open_order();
    test_sat_clip();
    test_sat_saturates();
    test_no_zero_row();
    test_params_changed();
    test_row_epoch();
    test_status_buf();

    if (fails) {
        printf("%d CHECK(S) FAILED\n", fails);
        return 1;
    }
    puts("test_wf_write_plan: OK");
    return 0;
}
