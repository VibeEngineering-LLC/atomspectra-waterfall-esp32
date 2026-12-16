#pragma once
#include <stdbool.h>
#include <stdint.h>

#define WF_CLAIM_NONE      0xFFFFFFFFu
#define WF_CLAIM_MAX_DROPS 4   /* empty files dropped per claim call */

typedef struct {
    uint32_t (*oldest)(void *ctx);                           /* oldest completed segment index or WF_CLAIM_NONE */
    bool     (*size_of)(void *ctx, uint32_t idx, long *size); /* false: stat failed */
    bool     (*drop)(void *ctx, uint32_t idx);               /* delete empty file + registry cleanup; true if removed */
} wf_claim_ops_t;

/*
 * Returns the index of the oldest non-empty completed segment.
 * Empty files at the head are dropped (up to WF_CLAIM_MAX_DROPS per call)
 * instead of stopping the upload queue (release-gate 1.2.42 P2-1).
 */
static inline uint32_t wf_offload_claim_pick(const wf_claim_ops_t *o, void *ctx, long *size_out)
{
    for (int drops = 0; ; drops++) {
        uint32_t idx = o->oldest(ctx);
        if (idx == WF_CLAIM_NONE) return WF_CLAIM_NONE;
        long sz = 0;
        if (!o->size_of(ctx, idx, &sz)) return WF_CLAIM_NONE;   /* stat failed: retry on next claim */
        if (sz > 0) { if (size_out) *size_out = sz; return idx; }
        if (drops >= WF_CLAIM_MAX_DROPS) return WF_CLAIM_NONE;  /* bounded per call */
        if (!o->drop(ctx, idx)) return WF_CLAIM_NONE;           /* could not delete: retry later */
    }
}
