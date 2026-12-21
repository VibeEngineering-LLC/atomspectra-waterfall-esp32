#pragma once
#include "acq_watch.h"

// One automatic request per uninterrupted gap. Even a new gap must respect
// the rate limit. Unsigned elapsed times tolerate the 32-bit ms rollover.
#define SHO_GAP_MS 2000u
#define SHO_QUIET_MS 600u
#define SHO_LIMIT_MS 30000u
#define SHO_TEST_MS 3000u
#define SHO_FRESH_MS 1500u
typedef struct {
    uint32_t commits, reset_gen, since, last_request;
    bool active, requested, cooling;
} sho_watch_t;

// Only the watchdog sees a frozen counter. Real commits remain visible in
// diagnostics, including during a test. All timestamps use modular ms.
typedef struct {
    uint32_t real, latest, started, finished, hidden, sent;
    uint8_t streak;
    bool active, cancelled, cooling;
} sho_test_t;

static inline void sho_test_end(sho_test_t *t, uint32_t now)
{
    if (!t->active) return;
    t->cancelled = now - t->started < SHO_TEST_MS;
    t->finished = t->cancelled ? now : t->started + SHO_TEST_MS;
    t->active = false;
}

static inline bool sho_test_start(sho_test_t *t, sho_watch_t *w, uint32_t now,
                                  uint32_t gen, uint32_t commits, uint8_t intent,
                                  bool ready)
{
    if (!ready || intent != ACQ_INTENT_RUN || t->active || !w->active ||
        gen != w->reset_gen || w->requested || t->streak < 3 ||
        now - t->latest > SHO_FRESH_MS || commits != t->real ||
        (t->cooling && now - t->started < SHO_LIMIT_MS) ||
        (w->cooling && now - w->last_request < SHO_LIMIT_MS)) return false;
    t->active = t->cooling = true;
    t->cancelled = false;
    t->finished = t->hidden = t->sent = 0;
    t->started = w->since = now;
    return true;
}

static inline uint32_t sho_test_observe(sho_test_t *t, const sho_watch_t *w, uint32_t now,
                                        uint32_t commits, uint32_t gen, uint8_t intent,
                                        bool ready)
{
    bool eligible = ready && intent == ACQ_INTENT_RUN && w->active && gen == w->reset_gen;
    if (t->cooling && now - t->started >= SHO_LIMIT_MS) t->cooling = false;
    if (!eligible || now - t->latest > SHO_FRESH_MS) t->streak = 0;
    if (t->active && (!t->streak || now - t->started >= SHO_TEST_MS))
        sho_test_end(t, now);
    if (commits != t->real) {
        if (t->active) t->hidden += commits - t->real;
        if (commits - t->real != 1) t->streak = 0;
        if (eligible && t->streak < 3) ++t->streak;
        t->latest = now;
        t->real = commits;
    }
    return t->active ? w->commits : commits;
}

static inline void sho_requested(sho_watch_t *w, uint32_t now)
{
    w->requested = w->cooling = true;
    w->last_request = now;
}

static inline bool sho_poll(sho_watch_t *w, uint32_t now, uint32_t commits,
                            uint32_t reset_gen, uint8_t intent, bool ready,
                            uint32_t last_tx, uint32_t *commit_ms)
{
    if (w->cooling && now - w->last_request >= SHO_LIMIT_MS) w->cooling = false;
    if (commits != w->commits) {
        w->commits = commits;
        *commit_ms = now;
        w->since = now;
        w->requested = false;
    }
    if (!ready || intent != ACQ_INTENT_RUN) {
        w->active = false;
        return false;
    }
    if (!w->active || reset_gen != w->reset_gen) {
        w->active = true;
        w->reset_gen = reset_gen;
        w->since = now;
        w->requested = false;
    }
    return !w->requested && !w->cooling && now - w->since >= SHO_GAP_MS &&
           now - last_tx >= SHO_QUIET_MS;
}
