#pragma once
/* aswf_v6.h - ASWF v6 row/trailer encoding (host-pure) */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include <stdarg.h>

/* --- Layout constants --- */
#define ASWF6_CHANNELS      8192
#define ASWF6_SPECTRUM      16384
#define ASWF6_ROW_STRIDE    16426
#define ASWF6_ROW_COVERS    16422
#define ASWF6_ROW_TAIL      42
#define ASWF6_TRAILER       64
#define ASWF6_HDR_RESERVE   4096

/* --- Row flag bits --- */
#define ASWF6_F_SAT              (1u << 0)
#define ASWF6_F_ZERO_AFTER_RESET (1u << 1)
#define ASWF6_F_RESYNC_BEFORE    (1u << 2)
#define ASWF6_F_DEV_TIME_BACK    (1u << 3)
#define ASWF6_F_GAP_BEFORE       (1u << 4)
#define ASWF6_F_SESSION_FIRST    (1u << 5)
#define ASWF6_F_CLOCK_UNSYNCED   (1u << 6)
#define ASWF6_F_REBOOT_BEFORE    (1u << 7)
#define ASWF6_F_GAP_RING         (1u << 8)
#define ASWF6_F_GAP_OPEN_FAIL    (1u << 9)
#define ASWF6_F_GAP_WRITE_FAIL   (1u << 10)
#define ASWF6_F_GAP_PERSIST      (1u << 11)
#define ASWF6_F_GAP_TAIL_LOST    (1u << 12)
#define ASWF6_F_GAP_SHUTDOWN     (1u << 13)
#define ASWF6_F_CLEARED          (1u << 14)
#define ASWF6_F_DEVICE_RESET     (1u << 15)
#define ASWF6_F_CAUSES           0x3F00u

/* --- CRC32 (zlib, poly 0xEDB88320) --- */

static inline uint32_t aswf6_crc32_upd(uint32_t crc, const uint8_t *p, size_t n)
{
    size_t i;
    int b;
    for (i = 0; i < n; i++) {
        crc ^= (uint32_t)p[i];
        for (b = 0; b < 8; b++) {
            if (crc & 1u)
                crc = (crc >> 1) ^ 0xEDB88320u;
            else
                crc >>= 1;
        }
    }
    return crc;
}

static inline uint32_t aswf6_crc32(const uint8_t *p, size_t n)
{
    return aswf6_crc32_upd(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

/* --- Little-endian byte helpers (no pointer casts) --- */

static inline void aswf6_put16(uint8_t *d, uint16_t v)
{
    d[0] = (uint8_t)(v & 0xFFu);
    d[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void aswf6_put32(uint8_t *d, uint32_t v)
{
    d[0] = (uint8_t)(v & 0xFFu);
    d[1] = (uint8_t)((v >> 8) & 0xFFu);
    d[2] = (uint8_t)((v >> 16) & 0xFFu);
    d[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t aswf6_get16(const uint8_t *d)
{
    return (uint16_t)((uint16_t)d[0] | ((uint16_t)d[1] << 8));
}

static inline uint32_t aswf6_get32(const uint8_t *d)
{
    return (uint32_t)d[0]
         | ((uint32_t)d[1] << 8)
         | ((uint32_t)d[2] << 16)
         | ((uint32_t)d[3] << 24);
}

/* --- Row tail (42 bytes, follows 16384-byte spectrum) --- */

typedef struct {
    uint16_t duration;
    uint32_t timestamp;
    float latitude;
    float longitude;
    float dose_rate;
    float temperature;
    uint32_t rec_session;
    uint32_t row_seq;
    uint16_t row_flags;
    uint16_t sat_ch;
    uint32_t sat_lost;
} aswf6_row_t;

/* Pack row metadata into 42-byte tail; CRC covers spectrum + tail[0..37]. */
static inline void aswf6_row_tail(uint8_t out[ASWF6_ROW_TAIL],
                                  const uint8_t *spectrum,
                                  const aswf6_row_t *r)
{
    uint32_t f32;

    aswf6_put16(out + 0, r->duration);
    aswf6_put32(out + 2, r->timestamp);

    memcpy(&f32, &r->latitude, 4);
    aswf6_put32(out + 6, f32);
    memcpy(&f32, &r->longitude, 4);
    aswf6_put32(out + 10, f32);
    memcpy(&f32, &r->dose_rate, 4);
    aswf6_put32(out + 14, f32);
    memcpy(&f32, &r->temperature, 4);
    aswf6_put32(out + 18, f32);

    aswf6_put32(out + 22, r->rec_session);
    aswf6_put32(out + 26, r->row_seq);
    aswf6_put16(out + 30, r->row_flags);
    aswf6_put16(out + 32, r->sat_ch);
    aswf6_put32(out + 34, r->sat_lost);

    /* CRC over spectrum(16384) then out[0..37] */
    {
        uint32_t c = 0xFFFFFFFFu;
        c = aswf6_crc32_upd(c, spectrum, ASWF6_SPECTRUM);
        c = aswf6_crc32_upd(c, out, 38);
        c ^= 0xFFFFFFFFu;
        aswf6_put32(out + 38, c);
    }
}

/* --- Segment trailer (64 bytes) --- */

typedef struct {
    uint32_t rows;
    uint32_t row_seq_first;
    uint32_t row_seq_last;
    uint32_t seg_seq;
    uint32_t rec_session;
    uint32_t hdr_crc32;
    uint32_t sat_rows;
    uint32_t sat_lost_total;
    uint32_t rows_lost_in;
    uint32_t seg_flags;
    uint32_t saved_at;
} aswf6_trailer_t;

/* Pack trailer into 64-byte block with CRC. */
static inline void aswf6_trailer_pack(uint8_t out[ASWF6_TRAILER],
                                      const aswf6_trailer_t *t)
{
    memset(out, 0, ASWF6_TRAILER);

    /* magic "ASWT" */
    out[0] = 'A';
    out[1] = 'S';
    out[2] = 'W';
    out[3] = 'T';
    aswf6_put16(out + 4, 1u);       /* version */
    aswf6_put16(out + 6, 64u);      /* length */

    aswf6_put32(out + 8,  t->rows);
    aswf6_put32(out + 12, t->row_seq_first);
    aswf6_put32(out + 16, t->row_seq_last);
    aswf6_put32(out + 20, t->seg_seq);
    aswf6_put32(out + 24, t->rec_session);
    aswf6_put32(out + 28, t->hdr_crc32);
    /* out[32..35] reserved 0 */
    aswf6_put32(out + 36, t->sat_rows);
    aswf6_put32(out + 40, t->sat_lost_total);
    aswf6_put32(out + 44, t->rows_lost_in);
    aswf6_put32(out + 48, t->seg_flags);
    aswf6_put32(out + 52, t->saved_at);
    /* out[56..59] reserved 0 */

    aswf6_put32(out + 60, aswf6_crc32(out, 60));
}

/* Parse and validate trailer; returns true on success. */
static inline bool aswf6_trailer_parse(const uint8_t in[ASWF6_TRAILER],
                                       aswf6_trailer_t *t)
{
    if (in[0] != 'A' || in[1] != 'S' || in[2] != 'W' || in[3] != 'T')
        return false;
    if (aswf6_get16(in + 4) != 1u)
        return false;
    if (aswf6_get16(in + 6) != 64u)
        return false;
    if (aswf6_get32(in + 60) != aswf6_crc32(in, 60))
        return false;

    t->rows           = aswf6_get32(in + 8);
    t->row_seq_first  = aswf6_get32(in + 12);
    t->row_seq_last   = aswf6_get32(in + 16);
    t->seg_seq        = aswf6_get32(in + 20);
    t->rec_session    = aswf6_get32(in + 24);
    t->hdr_crc32      = aswf6_get32(in + 28);
    t->sat_rows       = aswf6_get32(in + 36);
    t->sat_lost_total = aswf6_get32(in + 40);
    t->rows_lost_in   = aswf6_get32(in + 44);
    t->seg_flags      = aswf6_get32(in + 48);
    t->saved_at       = aswf6_get32(in + 52);
    return true;
}

#define ASWF6_ROW_FIELDS \
    "[{\"name\":\"spectrum\",\"dtype\":\"uint16\",\"channels\":8192,\"offset\":0}," \
    "{\"name\":\"duration\",\"dtype\":\"uint16\",\"unit\":\"sec\",\"offset\":16384}," \
    "{\"name\":\"timestamp\",\"dtype\":\"uint32\",\"unit\":\"unix_sec\",\"meaning\":\"row_end\",\"offset\":16386}," \
    "{\"name\":\"latitude\",\"dtype\":\"float32\",\"unit\":\"deg\",\"offset\":16390}," \
    "{\"name\":\"longitude\",\"dtype\":\"float32\",\"unit\":\"deg\",\"offset\":16394}," \
    "{\"name\":\"dose_rate\",\"dtype\":\"float32\",\"unit\":\"usv_h\",\"offset\":16398}," \
    "{\"name\":\"temperature\",\"dtype\":\"float32\",\"unit\":\"celsius\",\"offset\":16402}," \
    "{\"name\":\"rec_session\",\"dtype\":\"uint32\",\"offset\":16406}," \
    "{\"name\":\"row_seq\",\"dtype\":\"uint32\",\"offset\":16410}," \
    "{\"name\":\"row_flags\",\"dtype\":\"uint16\",\"offset\":16414}," \
    "{\"name\":\"sat_ch\",\"dtype\":\"uint16\",\"offset\":16416}," \
    "{\"name\":\"sat_lost\",\"dtype\":\"uint32\",\"offset\":16418}," \
    "{\"name\":\"crc32\",\"dtype\":\"uint32\",\"algo\":\"crc32\",\"covers\":16422,\"offset\":16422}]"
