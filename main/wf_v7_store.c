#include "wf_v7_store.h"
#include "wf_v7_io.h"
#include <string.h>
#include "g64_enc.h"   /* verbatim copy of ESP32/scripts/aswf_v7_cycle/g64_enc.h (board-measured encoder) */
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#define WF_NOW() ((uint64_t)esp_timer_get_time())
#else
#define WF_NOW() UINT64_C(0)
#endif
uint64_t wf_v7_append_us, wf_v7_sync_us;
bool wf_v8_rotate_before(const aswf8_writer *w, uint32_t payload_len, uint64_t limit)
{
    uint64_t added = 56u + (uint64_t)payload_len + 136u;
    if (w->count % 256u == 0) added += 32u + (w->count ? 88u : 0u);
    if ((w->count + 1u) % 256u == 0) added += 48u;
    return w->count && (w->end > limit || added > limit - w->end);
}
uint32_t wf_v7_pack_row(const uint16_t *v, uint32_t n, uint8_t *out, size_t cap, uint8_t *code)
{
    if (code == NULL)
        return 0;
    if (v == NULL || out == NULL || n == 0u || n > 65536u || cap < WF_V7_PACK_BYTES(n)) {
        *code = 0xFF;
        return 0;
    }

    uint32_t raw = 2u * n;
    size_t   pos = 0;
    uint32_t grp[64];

    for (uint32_t i = 0; i < n; i += 64u) {
        uint32_t m = (n - i < 64u) ? (n - i) : 64u;
        for (uint32_t j = 0; j < m; j++)
            grp[j] = (uint32_t)v[i + j];
        pos += g64_enc_group(grp, m, out + pos);
        if (pos >= (size_t)raw)
            goto raw16;
    }

    /* G64 path: encoded size fits within raw byte budget */
    *code = 64;
    return (uint32_t)pos;

raw16:
    /* RAW16 fallback: overwrite with little-endian u16 values */
    for (uint32_t i = 0; i < n; i++) {
        out[2u * i]      = (uint8_t)(v[i] & 0xFFu);
        out[2u * i + 1u] = (uint8_t)(v[i] >> 8);
    }
    *code = 2;
    return raw;
}
uint64_t wf_v7_effective_free(uint64_t total, uint64_t used, uint64_t duplicated_open_bytes)
{
    /* Credit only the known open stream length, never arbitrary reservations. */
    uint64_t corrected = used > duplicated_open_bytes ? used - duplicated_open_bytes : 0;
    return corrected < total ? total - corrected : 0;
}
int wf_v8_append_sync(aswf8_writer *w, const aswf8_row *row, uint8_t tag, float dose, uint8_t *work, size_t cap)
{
    uint64_t t0 = WF_NOW();
    uint8_t fields[8] = {tag,0,4,0};
    uint32_t bits;
    memcpy(&bits,&dose,4);
    aswf8_put_u32(fields+4,bits);
    int rc = aswf8_append_fields(w, row, fields, tag ? sizeof fields : 0, work, cap);
    uint64_t t1 = WF_NOW();
    wf_v7_append_us = t1 - t0;
    wf_v7_sync_us = 0;   /* F18: never report the sync time of the previous row */
    if (rc) return rc;
    if (fflush(w->f) != 0) { w->broken = 1; rc = ASWF8_E_IO; }
    else if (w->sync(w->f, w->sync_context) != 0) { w->broken = 1; rc = ASWF8_E_SYNC; }
    wf_v7_sync_us = WF_NOW() - t1;
    return rc;
}

#ifndef ESP_PLATFORM /* ASWF7 fixtures for archive regression tests */
bool wf_v7_rotate_before(const aswf7_writer *w, uint32_t payload_len, uint64_t limit)
{
    uint64_t added = 48u + (uint64_t)payload_len + 136u;
    if (w->count % 256u == 0) added += 32u + (w->count ? 88u : 0u);
    if ((w->count + 1u) % 256u == 0) added += 48u;
    return w->count && (w->end > limit || added > limit - w->end);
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

#endif
