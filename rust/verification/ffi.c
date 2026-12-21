// Host smoke test. Link against the host release staticlib, never the Xtensa archive.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../main/spectrum_rust.h"

#ifdef NDEBUG
#error Assertions are required for this test
#endif

static uint32_t base[8192], shown[8192], dev[8192], saved[8192];

int main(void) {
    uint32_t base_time = 0, base_count = 0, shown_count = 10;
    shown[0] = 10;
    dev[8191] = 11;
    uint64_t n = wf_total(dev);
    assert(n == 11);
    assert(wf_defer(n, 10, false));
    assert(!wf_defer(n, 10, true));
    assert(wf_commit(base, shown, dev, n, 10, true, 11, &base_time, 10,
                     &base_count, &shown_count));
    assert(base_time == 10 && base_count == 10 && shown_count == 21);
    assert(shown[0] == 10 && shown[8191] == 11);
    assert(wf_pair_valid(base, shown, 10, 21, true, n));
    assert(!wf_pair_valid(base, shown, 10, 22, true, n));

    memcpy(saved, base, sizeof saved);
    memset(base, 0, sizeof base);
    assert(wf_restore_base(base, shown, saved, 10, 21, 10, 21, true));
    assert(!memcmp(base, saved, sizeof saved));
    uint64_t prior = wf_prior(base, shown, true, n);
    assert(prior == n && wf_legacy_total(base, shown) == n);
    assert(!wf_commit(base, shown, dev, n, prior, true, 11, &base_time, 21,
                      &base_count, &shown_count));
    assert(wf_total(shown) == 21 && shown_count == 21);
    assert(wf_read_action(false, true, false) == WF_RETRY);
    assert(wf_read_action(false, true, true) == WF_PROTECT);
    assert(!wf_epoch(1, 2));
    assert(wf_epoch(2, 2));
    assert(wf_counter(10, 21, UINT32_MAX, true) == UINT32_MAX);
    assert(wf_time(10, UINT32_MAX, true, false, 0, 1) == UINT32_MAX);
    puts("PASS C/Rust: fold, paired recovery, replay, protection, saturation");
    return 0;
}
