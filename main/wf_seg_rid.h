#pragma once
/* 1.2.45: record_id of an ASWF 7 segment for GET /api/waterfall/segments (host-pure).
 * The header is a 32-byte prefix ("ASW7", ..., u32 LE JSON length at +8) followed by the JSON
 * that wf_v7_seg_json writes; record_id is its third key, 32 lowercase hex digits (16 random bytes).
 * The parser accepts only a complete key + 32 hex digits + closing quote inside the JSON length. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WF_SEG_RID_PROBE 192u   /* bytes read from the file start: prefix + the JSON up to record_id */

static inline int wf_seg_rid_hex(uint8_t c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static inline bool wf_seg_rid_parse(const uint8_t *b, size_t n, uint8_t out[16])
{
    static const char key[] = "\"record_id\":\"";
    const size_t kl = sizeof key - 1u;
    if (b == NULL || out == NULL || n < 32u || (memcmp(b,"ASW7",4) && memcmp(b,"ASW8",4))) return false;
    uint32_t jl = (uint32_t)b[8] | (uint32_t)b[9] << 8 | (uint32_t)b[10] << 16 | (uint32_t)b[11] << 24;
    size_t end = (n - 32u < (size_t)jl) ? n : 32u + (size_t)jl;   /* JSON bytes actually present */
    for (size_t p = 32u; p + kl + 33u <= end; p++) {
        if (memcmp(b + p, key, kl) != 0) continue;
        const uint8_t *h = b + p + kl;
        if (h[32] != '"') return false;
        uint8_t id[16];
        for (int i = 0; i < 16; i++) {
            int hi = wf_seg_rid_hex(h[2 * i]), lo = wf_seg_rid_hex(h[2 * i + 1]);
            if (hi < 0 || lo < 0) return false;
            id[i] = (uint8_t)(hi << 4 | lo);
        }
        memcpy(out, id, 16);
        return true;
    }
    return false;
}

/* JSON value for the list: "\"<32 hex>\"" or "null"; cap >= 35 */
static inline void wf_seg_rid_json(char *s, size_t cap, bool ok, const uint8_t id[16])
{
    static const char hx[] = "0123456789abcdef";
    if (!ok || id == NULL || cap < 35u) { snprintf(s, cap, "null"); return; }
    s[0] = '"';
    for (int i = 0; i < 16; i++) { s[1 + 2 * i] = hx[id[i] >> 4]; s[2 + 2 * i] = hx[id[i] & 15]; }
    s[33] = '"';
    s[34] = '\0';
}
