#ifndef G64_ENC_H
#define G64_ENC_H

#ifndef G64_FN
#define G64_FN g64_encode_row
#endif

#include <stdint.h>
#include <stddef.h>
#include <string.h>

static size_t g64_enc_group(const uint32_t *grp, size_t m, uint8_t *dst) {
    uint32_t or_all = 0;
    size_t k = 0, big = 0;
    for (size_t i = 0; i < m; i++) {
        uint32_t val = grp[i];
        or_all |= val;
        if (val) {
            k++;
            if (val >= 4) big++;
        }
    }

    if (or_all == 0) {
        *dst = 0;
        return 1;
    }

    unsigned w;
    if (or_all < 2) w = 1;
    else if (or_all < 4) w = 2;
    else if (or_all < 16) w = 4;
    else if (or_all < 256) w = 8;
    else if (or_all < 65536) w = 16;
    else w = 32;

    size_t bp_size = (m * (size_t)w + 7) / 8;
    size_t sp_size = k + 4 * big;

    if (sp_size < bp_size) {
        *dst++ = (uint8_t)(128 + k);
        for (size_t i = 0; i < m; i++) {
            uint32_t val = grp[i];
            if (!val) continue;
            unsigned t;
            if (val >= 4) t = 3;
            else t = (unsigned)val - 1u;
            *dst++ = (uint8_t)(i | (t << 6));
            if (t == 3) {
                dst[0] = (uint8_t)val;
                dst[1] = (uint8_t)(val >> 8);
                dst[2] = (uint8_t)(val >> 16);
                dst[3] = (uint8_t)(val >> 24);
                dst += 4;
            }
        }
        return 1 + sp_size;
    }

    *dst++ = (uint8_t)w;
    uint8_t *p = dst;
    if (w <= 8) {
        uint32_t acc = 0;   // bits < 8 before adding w <= 8 bits
        unsigned bits = 0;
        for (size_t i = 0; i < m; i++) {
            acc |= grp[i] << bits;
            bits += (unsigned)w;
            if (bits >= 8) {
                *p++ = (uint8_t)acc;
                acc >>= 8;
                bits -= 8;
            }
        }
        if (bits) *p++ = (uint8_t)acc;
    } else if (w == 16) {
        for (size_t i = 0; i < m; i++) {
            p[0] = (uint8_t)grp[i];
            p[1] = (uint8_t)(grp[i] >> 8);
            p += 2;
        }
    } else {
        for (size_t i = 0; i < m; i++) {
            p[0] = (uint8_t)grp[i];
            p[1] = (uint8_t)(grp[i] >> 8);
            p[2] = (uint8_t)(grp[i] >> 16);
            p[3] = (uint8_t)(grp[i] >> 24);
            p += 4;
        }
    }
    return 1 + bp_size;
}

size_t G64_FN(const uint32_t *v, size_t n, uint8_t *out, uint8_t *code) {
    uint32_t max_val = 0;
    for (size_t i = 0; i < n; i++) {
        if (v[i] > max_val) max_val = v[i];
    }

    if (max_val == 0) {
        *code = 0;
        return 0;
    }

    uint32_t raw;
    if (max_val < 256) raw = 1;
    else if (max_val < 65536) raw = 2;
    else raw = 4;

    uint8_t *p = out;
    size_t remaining = n;
    const uint32_t *src = v;
    while (remaining) {
        size_t m = remaining < 64 ? remaining : 64;
        size_t len = g64_enc_group(src, m, p);
        p += len;
        src += m;
        remaining -= m;
    }
    size_t g64_len = (size_t)(p - out);

    if (g64_len < n * (size_t)raw) {
        *code = 64;
        return g64_len;
    }

    if (raw == 1) {
        for (size_t i = 0; i < n; i++) out[i] = (uint8_t)v[i];
    } else if (raw == 2) {
        for (size_t i = 0; i < n; i++) {
            out[2 * i]     = (uint8_t)v[i];
            out[2 * i + 1] = (uint8_t)(v[i] >> 8);
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            out[4 * i]     = (uint8_t)v[i];
            out[4 * i + 1] = (uint8_t)(v[i] >> 8);
            out[4 * i + 2] = (uint8_t)(v[i] >> 16);
            out[4 * i + 3] = (uint8_t)(v[i] >> 24);
        }
    }
    *code = raw;
    return n * (size_t)raw;
}

#endif /* G64_ENC_H */
