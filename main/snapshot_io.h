#pragma once
#include "spectrum_rust.h"
// Native spectrum_data_t prefix. Legacy files have no trailer.
// Includes require spectrum_data_t, imp_crc32 and the reset marker paths.
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <string.h>
#include <errno.h>

typedef struct {
    uint64_t epoch;
    uint32_t magic;
    uint32_t crc;
} snapshot_tail_t;
#define SNAP_MAGIC UINT32_C(0x31534657)
#define MARK_PENDING 'P' // legacy: submission cannot be excluded
#define MARK_QUEUED 'Q'
#define MARK_INFLIGHT 'I'
#define MARK_DELIVERED 'D'
#define RESET_MARK_TMP RESET_MARK_FILE ".tmp"

static bool snapshot_length(const char *path, size_t expected)
{
    struct stat st;
    return stat(path, &st) == 0 && st.st_size >= 0 && (uint64_t)st.st_size == expected;
}

static bool snapshot_close(FILE *f, const char *path, size_t expected)
{
    bool clean = fflush(f) == 0 && !ferror(f);
    int closed = fclose(f);
    return clean && !closed && snapshot_length(path, expected);
}

static uint32_t snapshot_crc(const spectrum_data_t *snap, const snapshot_tail_t *tail)
{
    return imp_crc32((const uint8_t *)tail, offsetof(snapshot_tail_t, crc),
                     imp_crc32((const uint8_t *)snap, sizeof(*snap), 0));
}

static inline bool snapshot_finish(FILE *f, const char *path, const spectrum_data_t *snap, uint64_t epoch)
{
    snapshot_tail_t tail = { epoch, SNAP_MAGIC, 0 };
    tail.crc = snapshot_crc(snap, &tail);
    bool wrote = fwrite(&tail, sizeof(tail), 1, f) == 1;
    return snapshot_close(f, path, sizeof(*snap) + sizeof(tail)) && wrote;
}

// NULL expected is for manual backup export only.
static inline bool snapshot_open_error(bool *io_error)
{
    *io_error = errno != ENOENT;
    return false;
}

static bool snapshot_read_checked(const char *path, spectrum_data_t *out, const uint64_t *expected,
                                  bool *io_error)
{
    struct stat st;
    *io_error = false;
    if (stat(path, &st)) return snapshot_open_error(io_error);
    bool tagged = (size_t)st.st_size == sizeof(*out) + sizeof(snapshot_tail_t);
    if (!tagged && (size_t)st.st_size != sizeof(*out)) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return snapshot_open_error(io_error);
    snapshot_tail_t tail;
    bool complete = fread(out, 1, sizeof(*out), f) == sizeof(*out) &&
                    (!tagged || fread(&tail, 1, sizeof(tail), f) == sizeof(tail)) &&
                    fgetc(f) == EOF && feof(f) && !ferror(f);
    if (fclose(f) || !complete) {
        *io_error = true;
        return false;
    }
    if (((const uint8_t *)out)[offsetof(spectrum_data_t, valid)] > 1 ||
        ((const uint8_t *)out)[offsetof(spectrum_data_t, calib_valid)] > 1) return false;
    if (!tagged) return !expected || wf_epoch(0, *expected);
    return tail.magic == SNAP_MAGIC && (!expected || wf_epoch(tail.epoch, *expected)) &&
           tail.crc == snapshot_crc(out, &tail);
}

static inline bool snapshot_read(const char *path, spectrum_data_t *out, const uint64_t *expected)
{
    bool error;
    return snapshot_read_checked(path, out, expected, &error);
}

// Preserve byte zero for older readers. Only replace the previous marker
// after a complete write. A legacy one-byte marker requires a fresh epoch.
static bool marker_store(char state, uint64_t epoch)
{
    uint8_t bytes[13];
    bytes[0] = (uint8_t)state;
    memcpy(bytes + 1, &epoch, 8);
    uint32_t crc = imp_crc32(bytes, 9, 0);
    memcpy(bytes + 9, &crc, 4);
    FILE *f = fopen(RESET_MARK_TMP, "wb");
    if (!f) return false;
    bool wrote = fwrite(bytes, 1, sizeof(bytes), f) == sizeof(bytes);
    if (snapshot_close(f, RESET_MARK_TMP, sizeof(bytes)) && wrote &&
        rename(RESET_MARK_TMP, RESET_MARK_FILE) == 0) return true;
    unlink(RESET_MARK_TMP);
    return false;
}

typedef enum { MARK_ABSENT, MARK_LEGACY, MARK_VALID, MARK_ERROR } marker_result_t;
static marker_result_t marker_read(char *state, uint64_t *epoch)
{
    struct stat st;
    if (stat(RESET_MARK_FILE, &st) != 0)
        return errno == ENOENT ? MARK_ABSENT : MARK_ERROR;
    FILE *f = fopen(RESET_MARK_FILE, "rb");
    if (!f) return MARK_ERROR;
    uint8_t bytes[14];
    size_t n = fread(bytes, 1, sizeof(bytes), f);
    bool ok = feof(f) && !ferror(f);
    if (fclose(f) || !ok || (n != 1 && n != 13) || (size_t)st.st_size != n ||
        (bytes[0] != MARK_PENDING && bytes[0] != MARK_DELIVERED &&
         (n != 13 || (bytes[0] != MARK_QUEUED && bytes[0] != MARK_INFLIGHT)))) return MARK_ERROR;
    if (n == 1) { *state = bytes[0]; return MARK_LEGACY; }
    uint32_t crc;
    uint64_t id;
    memcpy(&id, bytes + 1, 8);
    memcpy(&crc, bytes + 9, 4);
    if ((!id && bytes[0] != MARK_INFLIGHT) || crc != imp_crc32(bytes, 9, 0)) return MARK_ERROR;
    *epoch = id;
    *state = bytes[0];
    return MARK_VALID;
}

#define SNAP_PAIR UINT32_C(0x32534657)
#define PAIR_BYTES (2u * sizeof(spectrum_data_t))
#define PAIR_FILE_BYTES (PAIR_BYTES + sizeof(snapshot_tail_t))

// Only the base record uses these formerly zero fields. Both words and
// the extension version are covered by the existing CRC over the pair.
#define SNAP_DEV_TOTAL_V1 UINT32_C(0x31544F54)
static inline void snapshot_set_device_total(spectrum_data_t *base, uint64_t total)
{
    base->pulse_width = SNAP_DEV_TOTAL_V1;
    base->cps = (uint32_t)total;
    base->lost_impulses = (uint32_t)(total >> 32);
}

static inline uint64_t snapshot_device_total(const spectrum_data_t *base)
{
    return ((uint64_t)base->lost_impulses << 32) | base->cps;
}

static inline bool snapshot_total_valid(const spectrum_data_t *base)
{
    if (base->pulse_width == 0) return true; // pair written before the extension
    return base->pulse_width == SNAP_DEV_TOTAL_V1 &&
           snapshot_device_total(base) <= (uint64_t)SPECTRUM_CHANNELS * UINT32_MAX;
}

// The original valid byte is cleared before writing: an interrupted file
// ending exactly at the legacy boundary must not pass the legacy reader.
static bool snapshot_pair_finish(FILE *f, const char *path, const spectrum_data_t *pair,
                                 uint64_t epoch, uint32_t body_crc)
{
    snapshot_tail_t tail = { epoch, SNAP_PAIR, 0 };
    tail.crc = imp_crc32((const uint8_t *)&tail, offsetof(snapshot_tail_t, crc), body_crc);
    bool wrote = !pair[0].valid && pair[1].valid && snapshot_total_valid(pair + 1) && fwrite(&tail, sizeof(tail), 1, f) == 1;
    return snapshot_close(f, path, PAIR_FILE_BYTES) && wrote;
}

// Check disk contents, including trailer and EOF. A cached CRC alone
// cannot detect media damage or replacement with a same-length file.
static inline bool snapshot_pair_matches(const char *path, const spectrum_data_t *pair,
                                         uint64_t epoch, uint32_t body_crc)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t block[256];
    const uint8_t *src = (const uint8_t *)pair;
    bool ok = true;
    for (size_t i = 0; ok && i < PAIR_BYTES; i += sizeof(block)) {
        size_t n = PAIR_BYTES - i;
        if (n > sizeof(block)) n = sizeof(block);
        ok = fread(block, 1, n, f) == n && !memcmp(block, src + i, n);
    }
    snapshot_tail_t expected = {epoch, SNAP_PAIR, 0}, tail;
    expected.crc = imp_crc32((const uint8_t *)&expected, offsetof(snapshot_tail_t, crc), body_crc);
    ok = ok && fread(&tail, sizeof(tail), 1, f) == 1 &&
         !memcmp(&tail, &expected, sizeof(tail)) && fgetc(f) == EOF && feof(f) && !ferror(f);
    return !fclose(f) && ok;
}

// base is private scratch. The caller may publish it only on success with
// *paired == true. Never pass the live base as scratch.
static bool snapshot_pair_read_checked(const char *path, spectrum_data_t *out, const uint64_t *expected,
                                       spectrum_data_t *base, bool *paired, bool *io_error)
{
    struct stat st;
    *paired = false;
    *io_error = false;
    if (stat(path, &st)) return snapshot_open_error(io_error);
    if ((size_t)st.st_size != PAIR_FILE_BYTES)
        return snapshot_read_checked(path, out, expected, io_error) && out->valid;
    if (!base) { *io_error = true; return false; }
    FILE *f = fopen(path, "rb");
    if (!f) return snapshot_open_error(io_error);
    snapshot_tail_t tail;
    bool ok = fread(out, sizeof(*out), 1, f) == 1 &&
              fread(base, sizeof(*base), 1, f) == 1 &&
              fread(&tail, sizeof(tail), 1, f) == 1 &&
              fgetc(f) == EOF && feof(f) && !ferror(f);
    if (fclose(f) || !ok) {
        *io_error = true;
        return false;
    }
    if (tail.magic != SNAP_PAIR ||
        (expected && !wf_epoch(tail.epoch, *expected))) return false;
    uint32_t crc = imp_crc32((const uint8_t *)out, sizeof(*out), 0);
    crc = imp_crc32((const uint8_t *)base, sizeof(*base), crc);
    crc = imp_crc32((const uint8_t *)&tail, offsetof(snapshot_tail_t, crc), crc);
    if (crc != tail.crc) return false;
    // A coherent CRC with an impossible payload can indicate an incompatible
    // writer. Use the protected retry path, never replace that file on boot.
    if (((const uint8_t *)out)[offsetof(spectrum_data_t, valid)] != 0 ||
        ((const uint8_t *)out)[offsetof(spectrum_data_t, calib_valid)] > 1 ||
        ((const uint8_t *)base)[offsetof(spectrum_data_t, valid)] != 1 ||
        !snapshot_total_valid(base) ||
        !wf_pair_valid(base->bins, out->bins, base->total_counts, out->total_counts,
                       base->pulse_width == SNAP_DEV_TOTAL_V1, snapshot_device_total(base))) {
        *io_error = true;
        return false;
    }
    out->valid = true;
    *paired = true;
    return true;
}

static bool snapshot_pair_read(const char *path, spectrum_data_t *out, const uint64_t *expected,
                               spectrum_data_t *base, bool *paired)
{
    bool error;
    return snapshot_pair_read_checked(path, out, expected, base, paired, &error);
}
