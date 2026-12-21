#pragma once
#include <stdint.h>
#define IN21_FIELDS(F) \
 F(depth) F(fallback) F(errors) F(cancelled) F(done_a) F(done_b) F(order_errors) \
 F(event_samples) F(batch_extra) F(wait_us) F(wait_max_us) F(callback_us) F(callback_max_us) \
 F(submit_us) F(submit_max_us) F(rearm_us) F(rearm_max_us) F(over_4ms) \
 F(oe_boot) F(oe_run) F(oe_prior_rearm_us) F(oe_wait_us) F(oe_rearm_us) F(oe_slot) F(oe_phase)
#define IN21_MEMBER(n) uint32_t n;
typedef struct { IN21_FIELDS(IN21_MEMBER) int64_t oe_last_us; } in21_stats;
void in21_snapshot(in21_stats *out);
void in21_ready(int ready);
