#pragma once

/* Read-only scanner for native RAW16 files emitted by this firmware.
 * A damaged or incomplete suffix never becomes a visible row. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "vendor/aswf7/aswf7_writer.h"

typedef struct {
    uint64_t size, data_start, block, generation, duration_us;
    uint32_t rows, channels, hdr_crc, session, first_seq, last_seq;
    int64_t first_end_ticks;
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
    return !memcmp(b, "CKP7", 4) && aswf7_get_u32(b + 4) == (uint32_t)closed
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
    if (memcmp(b, "ASW7", 4) || aswf7_get_u32(b + 4) != 0x00040007u ||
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

/* 1 = validated row, 0 = end or torn suffix, -1 = damaged suffix or I/O error.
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
        if (!memcmp(b, "STA7", 4)) {
            size_t n = aswf7_make_state(expected, s->hdr_crc, s->generation + 1, s->rows,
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
            if (memcmp(b, "BLK7", 4) || fread(b + 4, 1, 28, f) != 28 ||
                aswf7_make_block(f, s->data_start, s->rows / 256u,
                                 s->block, offset, expected) != ASWF7_OK ||
                memcmp(b, expected, 32) || fseek(f, pos + 32, SEEK_SET)) goto broken;
            remaining -= 32;
            if (s->rows) {
                size_t n = aswf7_make_state(expected, s->hdr_crc, s->rows / 256u,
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
        uint32_t payload = 2u * s->channels;
        if (remaining < 48u + payload) goto end;
        if (memcmp(b, "ROW7", 4) || fread(b + 4, 1, 40, f) != 40 ||
            aswf7_get_u32(b + 4) != 48u + payload || aswf7_get_u64(b + 8) != s->rows ||
            aswf7_get_u32(b + 40) != 2) goto broken;
        uint32_t session = aswf7_get_u32(b + 32), seq = aswf7_get_u32(b + 36);
        if (s->rows && (session != s->session || seq != s->last_seq + 1u)) goto broken;
        uint64_t raw_time = aswf7_get_u64(b + 16), duration = aswf7_get_u64(b + 24);
        int64_t time = raw_time <= INT64_MAX ? (int64_t)raw_time :
                       INT64_MIN + (int64_t)(raw_time - (UINT64_C(1) << 63));
        uint32_t crc = ASWF7_CRC32(0, b, 44);
        for (size_t i = 0; i < payload;) {
            size_t n = payload - i < sizeof b ? payload - i : sizeof b;
            if (fread(b, 1, n, f) != n) goto broken;
            crc = ASWF7_CRC32(crc, b, n);
            if (buf) for (size_t j = 0; j < n; j += 2)
                buf[(i + j) / 2] = (uint16_t)(b[j] | ((uint16_t)b[j+1] << 8));
            i += n;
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
