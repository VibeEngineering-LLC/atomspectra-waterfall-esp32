#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <inttypes.h>
#include <stdio.h>

#define SHOTRACE_CAP 256u
#define SHOTRACE_JSON_CAP (160u + 80u * SHOTRACE_CAP)
typedef enum {
    ST_HIST_START, ST_HIST_LAST, ST_COMMIT, ST_STAT, ST_COLLECTING, ST_OTHER,
    ST_MANUAL_BEGIN, ST_MANUAL_END, ST_AUTO_BEGIN, ST_AUTO_END
} shotrace_kind_t;
typedef struct {
    uint64_t us;
    uint32_t value;
    shotrace_kind_t kind;
} shotrace_event_t;
typedef struct {
    uint64_t latest;
    shotrace_event_t events[SHOTRACE_CAP];
} shotrace_ring_t;

static inline uint64_t shotrace_oldest(uint64_t latest)
{
    if (!latest) return 0;
    return latest > SHOTRACE_CAP ? latest - SHOTRACE_CAP + 1 : 1;
}

// Callers serialize a single slot at a time. No formatting inside the lock.
static inline void shotrace_push(shotrace_ring_t *r, uint64_t us, shotrace_kind_t kind,
                                 uint32_t value)
{
    r->events[r->latest % SHOTRACE_CAP] = (shotrace_event_t){us, value, kind};
    ++r->latest;
}

static inline bool shotrace_read(const shotrace_ring_t *r, uint64_t seq, shotrace_event_t *e)
{
    if (seq == 0 || seq > r->latest || seq < shotrace_oldest(r->latest)) return false;
    *e = r->events[(seq - 1) % SHOTRACE_CAP];
    return true;
}

static inline bool shotrace_collecting(const uint8_t *p, size_t n)
{
    static const char reply[] = "-ok collecting";
    while (n && (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t')) { ++p; --n; }
    size_t k = sizeof(reply) - 1;
    return n >= k && memcmp(p, reply, k) == 0 &&
        (n == k || p[k] == 0 || p[k] == '\r' || p[k] == '\n' || p[k] == ' ' || p[k] == '\t');
}

static inline bool shotrace_stat(const uint8_t *p, size_t n, uint32_t *seconds)
{
    if (n < 10) return false;
    *seconds = p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return true;
}

static inline bool shotrace_hist(const uint8_t *p, size_t n, uint32_t channels,
                                 uint32_t *off, uint32_t *bins)
{
    if (n < 6 || (n - 2) % 4 || (n - 2) / 4 > channels) return false;
    *off = p[0] | ((uint32_t)p[1] << 8);
    *bins = (uint32_t)((n - 2) / 4);
    return *off <= channels - *bins;
}

typedef bool (*shotrace_reader_t)(uint64_t, shotrace_event_t *);

// All successful responses cover a complete contiguous range through latest.
// If a producer laps the reader, discard the partial JSON and retry a new cut.
static inline size_t shotrace_format(uint64_t since, uint64_t latest, uint64_t now,
                                     shotrace_reader_t read_one, char *buf, size_t cap)
{
    static const char *const names[] = {"hist_start","hist_last","commit","stat",
        "text_collecting","text_other","manual_begin","manual_end","auto_begin","auto_end"};
    uint64_t oldest = shotrace_oldest(latest);
    uint64_t skip = since > latest ? latest : since;
    uint64_t lost = oldest && skip < oldest - 1 ? oldest - 1 - skip : 0;
    int n = snprintf(buf, cap, "{\"now_us\":%" PRIu64 ",\"oldest\":%" PRIu64
                     ",\"latest\":%" PRIu64 ",\"lost\":%" PRIu64 ",\"events\":[",
                     now, oldest, latest, lost);
    if (n < 0 || (size_t)n >= cap) return 0;
    size_t pos = (size_t)n;
    for (uint64_t i = skip + lost; i < latest; ++i) {
        shotrace_event_t e;
        if (!read_one(i + 1, &e) || (unsigned)e.kind >= sizeof(names)/sizeof(names[0])) return 0;
        int64_t val = (e.kind == ST_AUTO_END || e.kind == ST_MANUAL_END) ?
                      (int64_t)(int32_t)e.value : (int64_t)e.value;
        n = snprintf(buf + pos, cap - pos, "%s[%" PRIu64 ",%" PRIu64 ",\"%s\",%" PRId64 "]",
                     i == skip + lost ? "" : ",", i + 1, e.us, names[e.kind], val);
        if (n < 0 || (size_t)n >= cap - pos) return 0;
        pos += (size_t)n;
    }
    if (cap - pos < 3) return 0;
    memcpy(buf + pos, "]}", 3);
    return pos + 2;
}
