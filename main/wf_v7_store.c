#include "wf_v7_store.h"
#include "wf_v7_io.h"
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#define WF_NOW() ((uint64_t)esp_timer_get_time())
#else
#define WF_NOW() UINT64_C(0)
#endif
uint64_t wf_v7_append_us, wf_v7_sync_us;
bool wf_v7_rotate_before(const aswf7_writer *w, uint32_t payload_len, uint64_t limit)
{
    uint64_t added = 48u + (uint64_t)payload_len + 136u;
    if (w->count % 256u == 0) added += 32u + (w->count ? 88u : 0u);
    if ((w->count + 1u) % 256u == 0) added += 48u;
    return w->count && (w->end > limit || added > limit - w->end);
}
uint64_t wf_v7_effective_free(uint64_t total, uint64_t used, uint64_t duplicated_open_bytes)
{
    /* Credit only the known open stream length, never arbitrary reservations. */
    uint64_t corrected = used > duplicated_open_bytes ? used - duplicated_open_bytes : 0;
    return corrected < total ? total - corrected : 0;
}
int wf_v7_append_sync(aswf7_writer *w, const aswf7_row *row, uint8_t *work, size_t cap)
{
    uint64_t t0 = WF_NOW();
    int rc = aswf7_append(w, row, work, cap);
    uint64_t t1 = WF_NOW();
    wf_v7_append_us = t1 - t0;
    wf_v7_sync_us = 0;   /* F18: never report the sync time of the previous row */
    if (rc) return rc;
    if (fflush(w->f) != 0) { w->broken = 1; rc = ASWF7_E_IO; }
    else if (w->sync(w->f, w->sync_context) != 0) { w->broken = 1; rc = ASWF7_E_SYNC; }
    wf_v7_sync_us = WF_NOW() - t1;
    return rc;
}
