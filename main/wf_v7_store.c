#include "wf_v7_store.h"
#include "wf_v7_io.h"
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
    int rc = aswf7_append(w, row, work, cap);
    if (rc) return rc;
    if (fflush(w->f) != 0) { w->broken = 1; return ASWF7_E_IO; }
    if (w->sync(w->f, w->sync_context) != 0) { w->broken = 1; return ASWF7_E_SYNC; }
    return ASWF7_OK;
}
