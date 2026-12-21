/* Standalone: cc -std=c11 -Wall -Wextra -Werror -Imain tests/host/test_wf_recover.c */
#include "wf_recover.h"
#include "wf_tail_plan.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    uint32_t prev[] = {0, 10, 90}, live[] = {2, 13, 95};
    wf_ref_hdr_t h = {WF_REF_MAGIC, 3, 42, 100, 60, 0};
    h.sum = wf_ref_checksum(&h, prev, 3);
    const size_t bytes = sizeof(h) + sizeof(prev);
    assert(wf_ref_pick(&h, prev, bytes, 3, 43) == WF_REF_USE_FILE);
    assert(wf_ref_pick(&h, prev, bytes, 3, 44) == WF_REF_FORCE_RESYNC);
    assert(wf_ref_pick(&h, prev, bytes - 1, 3, 43) == WF_REF_FORCE_RESYNC);
    prev[0]++;
    assert(wf_ref_pick(&h, prev, bytes, 3, 43) == WF_REF_FORCE_RESYNC);
    prev[0]--;
    assert(!wf_recover_live(0, true)); /* restored autosave */
    assert(!wf_recover_live(1, false));
    assert(wf_recover_live(1, true));
    wf_recover_t r;
#define TRY(end,total,reset,sn) wf_recover_check(&r,&h,prev,live,3,end,total,reset,"00112233",sn)
    assert(TRY(63, 110, false, "00112233"));
    assert(r.dur_s == 3 && r.counts == 10 && r.from_s == 60 && r.to_s == 63);
    assert(!wf_tail_should_row(false, 63, r.to_s, 5));
    assert(!wf_tail_should_row(true, 63, r.to_s, 5));
    assert(wf_tail_should_row(false, 68, r.to_s, 5));
    assert(TRY(121, 110, false, "") && r.dur_s == 61); /* legacy REF1 */
    assert(!TRY(121, 110, true, "") && !strcmp(r.state, "reset"));
    assert(!TRY(121, 110, false, "00000082") && !strcmp(r.state, "serial_mismatch"));
    assert(!TRY(60, 110, false, "") && !strcmp(r.state, "no_interval"));
    assert(!TRY(59, 110, false, ""));
    assert(!TRY(61, 99, false, ""));
    assert(!TRY(61, 109, false, "") && !strcmp(r.state, "count_mismatch"));
    assert(!TRY(60 + 65536, 110, false, ""));
    assert(TRY(60 + 65535, 110, false, ""));
    live[1] = 9;
    assert(!TRY(64, 106, false, "") && !strcmp(r.state, "channel_rollback"));
    live[1] = 65546;
    assert(!TRY(64, 65643, false, "") && !strcmp(r.state, "channel_overflow"));
    memcpy(live, prev, sizeof(prev));
    assert(TRY(64, 100, false, "") && r.counts == 0 && r.dur_s == 4);
    assert(!wf_recover_check(&r, NULL, prev, live, 3, 64, 100, false, "", ""));
    assert(!r.dur_s && !r.counts && !strcmp(r.state, "invalid_ref"));
    puts("wf_recover OK");
    return 0;
}
