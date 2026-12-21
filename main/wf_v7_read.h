#pragma once

/* Read-only scanner for native RAW16 files emitted by this firmware.
 * A damaged or incomplete suffix never becomes a visible row. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "vendor/aswf7/aswf7_writer.h"
#include "vendor/aswf8/aswf8_writer.h"
#include "vendor/aswf8/aswf8_fields.h"

typedef struct {
    uint64_t size, data_start, block, generation, duration_us;
    uint32_t rows, channels, hdr_crc, session, first_seq, last_seq;
    int64_t first_end_ticks;
    uint8_t major;
    bool completed, stopped, need_ckp;
} wf_v7_cursor_t;

typedef struct {
    int64_t end_ticks;
    uint64_t duration_us;
    uint32_t session, seq;
} wf_v7_record_t;

static inline bool wf_v7_ckp(const uint8_t *b, const wf_v7_cursor_t *s,
                            bool closed, uint64_t generation, uint64_t offset)
{
    return !(memcmp(b,"CKP",3) || b[3] != '0' + s->major) && aswf7_get_u32(b + 4) == (uint32_t)closed
        && aswf7_get_u64(b + 8) == generation && aswf7_get_u64(b + 16) == s->rows
        && aswf7_get_u64(b + 24) == offset && aswf7_get_u64(b + 32) == s->block
        && aswf7_get_u32(b + 40) == s->hdr_crc
        && ASWF7_CRC32(0, b, 44) == aswf7_get_u32(b + 44);
}

static inline bool wf_v7_read_open(FILE *f, wf_v7_cursor_t *s)
{
    uint8_t b[256];
    memset(s, 0, sizeof(*s));
    s->first_end_ticks = INT64_MIN;
    if (fseek(f, 0, SEEK_END)) return false;
    long size = ftell(f);
    if (size < 130 || fseek(f, 0, SEEK_SET) || fread(b, 1, 32, f) != 32)
        return false;
    uint32_t channels = b[12] | ((uint32_t)b[13] << 8);
    uint32_t json = aswf7_get_u32(b + 8);
    s->major = b[4];
    if ((s->major != 7 && s->major != 8) || memcmp(b,"ASW",3) ||
        b[3] != '0' + s->major || aswf7_get_u32(b+4) != (0x40000u | s->major) ||
        aswf7_get_u32(b + 16) != 31u || b[14] || b[15] ||
        aswf7_get_u32(b + 20) || aswf7_get_u32(b + 24) ||
        channels < 2 || channels > 8192 || json < 2 || json > 1048576 ||
        (uint64_t)json + 128 > (uint64_t)size) return false;

    s->size = (uint64_t)size;
    s->data_start = (uint64_t)json + 128;
    s->hdr_crc = aswf7_get_u32(b + 28);
    s->channels = channels;
    uint32_t crc = ASWF7_CRC32(0, b, 28);
    while (json) {
        size_t n = json < sizeof b ? json : sizeof b;
        if (fread(b, 1, n, f) != n) return false;
        crc = ASWF7_CRC32(crc, b, n);
        json -= n;
    }
    if (crc != s->hdr_crc || fread(b, 1, 96, f) != 96 ||
        !wf_v7_ckp(b, s, false, 0, s->data_start)) return false;
    for (size_t i = 48; i < 96; ++i) if (b[i]) return false;
    return true;
}

typedef struct {
    FILE *f;
    uint32_t left;      /* payload bytes not yet read from the file */
    uint32_t crc;       /* running CRC over every byte read from the file */
    size_t pos, len;    /* consumed / filled bytes of b */
    uint8_t b[256];
} wf_v7_src_t;

static inline bool wf_v7_src_take(wf_v7_src_t *s, uint8_t *dst, size_t n)
{
    while (n > 0) {
        if (s->pos == s->len) {
            uint32_t chunk = s->left < 256 ? s->left : 256;
            if (chunk == 0) return false;
            if (fread(s->b, 1, chunk, s->f) != chunk) return false;
            s->crc = ASWF7_CRC32(s->crc, s->b, chunk);
            s->left -= chunk;
            s->pos = 0;
            s->len = chunk;
        }
        size_t k = n < s->len - s->pos ? n : s->len - s->pos;
        memcpy(dst, s->b + s->pos, k);
        dst += k;
        s->pos += k;
        n -= k;
    }
    return true;
}

static inline bool wf_v7_put(uint16_t *buf, uint32_t i, uint32_t v)
{
    if (v > 65535) return false;
    if (buf != NULL) buf[i] = (uint16_t)v;
    return true;
}

static inline bool wf_v7_group(wf_v7_src_t *s, uint16_t *buf, uint32_t base, uint32_t m)
{
    uint8_t g[256], d;
    if (!wf_v7_src_take(s, &d, 1)) return false;
    if (d == 0) {
        for (uint32_t j = 0; j < m; j++)
            if (!wf_v7_put(buf, base + j, 0)) return false;
        return true;
    }
    if (d >= 129 && d <= 192) {
        uint32_t k = d - 128;
        if (k > m) return false;
        for (uint32_t j = 0; j < m; j++)
            if (!wf_v7_put(buf, base + j, 0)) return false;
        int prev = -1;
        for (uint32_t e = 0; e < k; e++) {
            uint8_t x;
            if (!wf_v7_src_take(s, &x, 1)) return false;
            uint32_t idx = x & 63u;
            uint32_t t = x >> 6;
            if ((int)idx <= prev || idx >= m) return false;
            prev = (int)idx;
            uint32_t val;
            if (t < 3) {
                val = t + 1;
            } else {
                if (!wf_v7_src_take(s, g, 4)) return false;
                val = (uint32_t)g[0] | (uint32_t)g[1] << 8 |
                      (uint32_t)g[2] << 16 | (uint32_t)g[3] << 24;
                if (val < 4) return false;
            }
            if (!wf_v7_put(buf, base + idx, val)) return false;
        }
        return true;
    }
    uint32_t w = d;
    if (w != 1 && w != 2 && w != 4 && w != 8 && w != 16 && w != 32)
        return false;
    uint32_t nbytes = (m * w + 7u) / 8u;
    if (!wf_v7_src_take(s, g, nbytes)) return false;
    for (uint32_t j = 0; j < m; j++) {
        uint32_t val;
        if (w <= 8) {
            uint32_t bit = j * w;
            val = (uint32_t)(g[bit / 8u] >> (bit % 8u)) & ((1u << w) - 1u);
        } else if (w == 16) {
            val = (uint32_t)g[2u * j] | (uint32_t)g[2u * j + 1] << 8;
        } else {
            val = (uint32_t)g[4u * j] | (uint32_t)g[4u * j + 1] << 8 |
                  (uint32_t)g[4u * j + 2] << 16 | (uint32_t)g[4u * j + 3] << 24;
        }
        if (!wf_v7_put(buf, base + j, val)) return false;
    }
    if ((m * w) % 8u != 0 && (g[nbytes - 1u] >> ((m * w) % 8u)) != 0)
        return false;
    return true;
}

static inline bool wf_v7_payload(wf_v7_src_t *s, uint16_t *buf, unsigned code, uint32_t channels)
{
    if (code == 0) {
        for (uint32_t i = 0; i < channels; i++)
            if (!wf_v7_put(buf, i, 0)) return false;
        return true;
    }
    if (code == 1 || code == 2 || code == 4) {
        for (uint32_t i = 0; i < channels; i++) {
            uint8_t q[4];
            if (!wf_v7_src_take(s, q, code)) return false;
            uint32_t val = 0;
            for (unsigned j = 0; j < code; j++)
                val |= (uint32_t)q[j] << (8u * j);
            if (!wf_v7_put(buf, i, val)) return false;
        }
        return true;
    }
    if (code == 64) {
        uint32_t base;
        for (base = 0; base < channels; base += 64u) {
            uint32_t m = 64u < channels - base ? 64u : channels - base;
            if (!wf_v7_group(s, buf, base, m)) return false;
        }
        return true;
    }
    return false;
}

/* 1 = validated row (codes 0, 1, 2, 4, 64; values above 65535 are damage), 0 = end or torn suffix, -1 = damaged suffix or I/O error.
 * This firmware never resumes a closed file. A closing pair is valid only at EOF.
 * Buf may be NULL for catalog scanning without materializing the spectrum. */
static inline int wf_v7_read_next(FILE *f, wf_v7_cursor_t *s, uint16_t *buf,
                                 size_t cap, wf_v7_record_t *out)
{
    uint8_t b[256], expected[88];
    if (s->stopped) return 0;
    if (buf && cap < s->channels) return -1;
    for (;;) {
        long pos = ftell(f);
        if (pos < 0 || (uint64_t)pos > s->size) goto broken;
        uint64_t offset = (uint64_t)pos;
        uint64_t remaining = s->size - offset;
        if (remaining < 4) goto end;
        if (fread(b, 1, 4, f) != 4) goto broken;

        if (s->need_ckp) {
            if (remaining < 48) goto end;
            if (fread(b + 4, 1, 44, f) != 44 ||
                !wf_v7_ckp(b, s, false, s->generation + 1, offset)) goto broken;
            s->generation++;
            s->need_ckp = false;
            continue;
        }
        if (!(memcmp(b,"STA",3) || b[3] != '0' + s->major)) {
            size_t n = (s->major==8 ? aswf8_make_state : aswf7_make_state)(expected, s->hdr_crc, s->generation + 1, s->rows,
                                        offset, s->block, s->session, s->first_seq, s->last_seq);
            if (remaining < n + 48) goto end;
            if (remaining != n + 48 || fread(b + 4, 1, n - 4, f) != n - 4 ||
                memcmp(b, expected, n) || fread(b, 1, 48, f) != 48 ||
                !wf_v7_ckp(b, s, true, s->generation + 1, offset)) goto broken;
            s->completed = true;
            goto end;
        }
        uint64_t new_block = s->block;
        if (s->rows % 256u == 0) {
            if (remaining < 32) goto end;
            if ((memcmp(b,"BLK",3) || b[3] != '0' + s->major) || fread(b + 4, 1, 28, f) != 28 ||
                (s->major==8 ? aswf8_make_block : aswf7_make_block)(f, s->data_start, s->rows / 256u,
                                 s->block, offset, expected) != ASWF7_OK ||
                memcmp(b, expected, 32) || fseek(f, pos + 32, SEEK_SET)) goto broken;
            remaining -= 32;
            if (s->rows) {
                size_t n = (s->major==8 ? aswf8_make_state : aswf7_make_state)(expected, s->hdr_crc, s->rows / 256u,
                                            s->rows, offset, s->block,
                                            s->session, s->first_seq, s->last_seq);
                if (remaining < n) goto end;
                if (fread(b, 1, n, f) != n || memcmp(b, expected, n)) goto broken;
                remaining -= n;
            }
            new_block = offset;
            if (remaining < 4) goto end;
            if (fread(b, 1, 4, f) != 4) goto broken;
        }
        if (remaining < 48u) goto end;
        if ((memcmp(b,"ROW",3) || b[3] != '0' + s->major) || fread(b + 4, 1, 40, f) != 40) goto broken;
        uint32_t length = aswf7_get_u32(b + 4);
        unsigned code = b[40];
        uint32_t ext = b[42] | ((uint32_t)b[43]<<8);
        if (ext > (s->major==8 ? 117u : 0u) || length < 48u+ext ||
            length-48u-ext > 4u * s->channels ||
            aswf7_get_u64(b + 8) != s->rows || b[41]) goto broken;
        uint32_t payload = length - 48u - ext;
        if (code == 0 || code == 1 || code == 2 || code == 4) {
            if (payload != code * s->channels) goto broken;
        } else if (code != 64) goto broken;
        if (remaining < length) goto end;
        uint32_t session = aswf7_get_u32(b + 32), seq = aswf7_get_u32(b + 36);
        if (s->rows && (session != s->session || seq != s->last_seq + 1u)) goto broken;
        uint64_t raw_time = aswf7_get_u64(b + 16), duration = aswf7_get_u64(b + 24);
        int64_t time = raw_time <= INT64_MAX ? (int64_t)raw_time :
                       INT64_MIN + (int64_t)(raw_time - (UINT64_C(1) << 63));
        wf_v7_src_t src;
        src.f = f; src.left = payload; src.crc = ASWF7_CRC32(0, b, 44); src.pos = 0; src.len = 0;
        if (!wf_v7_payload(&src, buf, code, s->channels) || src.left || src.pos != src.len) goto broken;
        uint32_t crc = src.crc;
        if (ext) {
            if (fread(b,1,ext,f)!=ext || !aswf8_valid_measurements(b,ext,duration)) goto broken;
            crc = ASWF7_CRC32(crc,b,ext);
        }
        if (fread(b, 1, 4, f) != 4 || aswf7_get_u32(b) != crc ||
            duration > UINT64_MAX - s->duration_us || s->rows == UINT32_MAX) goto broken;
        if (!s->rows) {
            s->session = session;
            s->first_seq = seq;
            s->first_end_ticks = time;
        }
        s->last_seq = seq;
        s->duration_us += duration;
        s->rows++;
        s->block = new_block;
        s->need_ckp = s->rows % 256u == 0;
        if (out) *out = (wf_v7_record_t){time, duration, session, seq};
        return 1;
    }
end:
    s->stopped = true;
    return 0;
broken:
    s->stopped = true;
    return -1;
}
