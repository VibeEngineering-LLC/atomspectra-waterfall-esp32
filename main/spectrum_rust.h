#pragma once
#include <stdbool.h>
#include <stdint.h>
// All arrays are distinct, aligned, initialized spans of exactly 8192 u32.
// Only base and shown can be written. The caller holds SPEC throughout
// publication and owns staging exclusively while computing the sum.
uint64_t wf_total(const uint32_t *dev);
bool wf_defer(uint64_t total, uint64_t previous, bool fresh);
bool wf_commit(uint32_t *base, uint32_t *shown, const uint32_t *dev,
               uint64_t total, uint64_t previous, bool fresh, uint32_t now,
               uint32_t *base_time, uint32_t shown_time,
               uint32_t *base_count, uint32_t *shown_count);
uint32_t wf_time(uint32_t base, uint32_t shown, bool valid, bool fresh,
                 uint32_t now, uint32_t drops);
uint64_t wf_legacy_total(const uint32_t *base, const uint32_t *shown);
bool wf_restore_base(uint32_t *base, const uint32_t *shown, const uint32_t *saved,
                     uint32_t saved_time, uint32_t shown_time,
                     uint32_t saved_count, uint32_t shown_count, bool paired);
enum { WF_SKIP = 0, WF_USE = 1, WF_RETRY = 2, WF_PROTECT = 3 };
uint32_t wf_read_action(bool ok, bool io_error, bool retried);
bool wf_epoch(uint64_t saved, uint64_t expected);
// exact may only be set for validated TOT1 records with saved <= 8192*UINT32_MAX.
uint64_t wf_prior(const uint32_t *base, const uint32_t *shown, bool exact, uint64_t saved);
uint32_t wf_counter(uint32_t base, uint32_t shown, uint64_t total, bool fold);
bool wf_pair_valid(const uint32_t *base, const uint32_t *shown,
                   uint32_t bc, uint32_t sc, bool exact, uint64_t saved);
