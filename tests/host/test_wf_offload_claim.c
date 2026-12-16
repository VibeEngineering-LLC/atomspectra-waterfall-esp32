#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "wf_offload_claim_plan.h"

static int g_fail;

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

#define FAKE_MAX 16
typedef struct {
    int      n;
    uint32_t idx[FAKE_MAX];
    long     size[FAKE_MAX];
    bool     present[FAKE_MAX];
    bool     stat_fails[FAKE_MAX];
    bool     drop_fails;
    int      drops;
} fake_t;

static void fake_add(fake_t *f, uint32_t idx, long size)
{
    int i = f->n;
    f->idx[i] = idx;
    f->size[i] = size;
    f->present[i] = true;
    f->stat_fails[i] = false;
    f->n++;
}

static uint32_t fake_oldest(void *ctx)
{
    fake_t *f = (fake_t *)ctx;
    uint32_t best = WF_CLAIM_NONE;
    for (int i = 0; i < f->n; i++) {
        if (!f->present[i])
            continue;
        if (best == WF_CLAIM_NONE || f->idx[i] < best)
            best = f->idx[i];
    }
    return best;
}

static bool fake_size_of(void *ctx, uint32_t idx, long *size)
{
    fake_t *f = (fake_t *)ctx;
    for (int i = 0; i < f->n; i++) {
        if (f->present[i] && f->idx[i] == idx) {
            if (f->stat_fails[i])
                return false;
            *size = f->size[i];
            return true;
        }
    }
    return false;
}

static bool fake_drop(void *ctx, uint32_t idx)
{
    fake_t *f = (fake_t *)ctx;
    if (f->drop_fails)
        return false;
    for (int i = 0; i < f->n; i++) {
        if (f->present[i] && f->idx[i] == idx) {
            if (f->size[i] != 0) {
                printf("FAIL drop of non-empty\n");
                g_fail++;
            }
            f->present[i] = false;
            f->drops++;
            return true;
        }
    }
    return false;
}

static const wf_claim_ops_t g_ops = {
    .oldest  = fake_oldest,
    .size_of = fake_size_of,
    .drop    = fake_drop,
};

int main(void)
{
    printf("empty_head_does_not_block\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        fake_add(&f, 10, 0);
        fake_add(&f, 11, 5000);
        fake_add(&f, 12, 7000);
        long sz = 0;
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, &sz);
        CHECK(r == 11);
        CHECK(sz == 5000);
        CHECK(f.drops == 1);
        CHECK(!f.present[0]);
        CHECK(f.present[1]);
    }

    printf("normal_head\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        fake_add(&f, 20, 100);
        fake_add(&f, 21, 0);
        long sz = 0;
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, &sz);
        CHECK(r == 20);
        CHECK(sz == 100);
        CHECK(f.drops == 0);
    }

    printf("all_empty\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        fake_add(&f, 1, 0);
        fake_add(&f, 2, 0);
        long sz = 0;
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, &sz);
        CHECK(r == WF_CLAIM_NONE);
        CHECK(f.drops == 2);
    }

    printf("empty_run_bounded\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        for (uint32_t i = 1; i <= 6; i++)
            fake_add(&f, i, 0);
        fake_add(&f, 7, 900);
        long sz = 0;
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, &sz);
        CHECK(r == WF_CLAIM_NONE);
        CHECK(f.drops == WF_CLAIM_MAX_DROPS);
        long sz2 = 0;
        uint32_t r2 = wf_offload_claim_pick(&g_ops, &f, &sz2);
        CHECK(r2 == 7);
        CHECK(sz2 == 900);
        CHECK(f.drops == 6);
    }

    printf("drop_fails_keeps_file\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        fake_add(&f, 30, 0);
        fake_add(&f, 31, 10);
        f.drop_fails = true;
        long sz = 0;
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, &sz);
        CHECK(r == WF_CLAIM_NONE);
        CHECK(f.present[0]);
        CHECK(f.drops == 0);
    }

    printf("stat_fails\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        fake_add(&f, 40, 10);
        f.stat_fails[0] = true;
        long sz = 0;
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, &sz);
        CHECK(r == WF_CLAIM_NONE);
        CHECK(f.drops == 0);
    }

    printf("empty_dir\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        long sz = 0;
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, &sz);
        CHECK(r == WF_CLAIM_NONE);
    }

    printf("null_size_out\n");
    {
        fake_t f;
        memset(&f, 0, sizeof f);
        fake_add(&f, 50, 77);
        uint32_t r = wf_offload_claim_pick(&g_ops, &f, NULL);
        CHECK(r == 50);
    }

    if (g_fail == 0) {
        printf("wf_offload_claim: ALL PASSED\n");
        return 0;
    }
    printf("wf_offload_claim: %d FAILED\n", g_fail);
    return 1;
}
