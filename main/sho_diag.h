#pragma once
#include "shotrace.h"

// Temporal observations only. There is no request ID on the wire.
#define SHO_DIAG_ACK_US 500000u
#define SHO_DIAG_WINDOW_US 3000000u
typedef enum {
    SHO_NONE, SHO_PENDING, SHO_WATCHING, SHO_COMPLETE, SHO_MISSED,
    SHO_EXPIRED, SHO_INTERRUPTED, SHO_TX_ERROR
} sho_diag_state_t;
typedef struct {
    uint64_t tx, ack, hist, commit;
    sho_diag_state_t state;
    bool pending;
} sho_diag_t;

static inline const char *sho_diag_name(sho_diag_state_t state)
{
    static const char *const names[] = {"none","pending","watching","complete",
        "missed","expired","interrupted","tx_error"};
    return (unsigned)state < sizeof(names)/sizeof(names[0]) ? names[state] : "none";
}

static inline void sho_diag_expire(sho_diag_t *d, uint64_t now)
{
    if (d->state == SHO_WATCHING && now - d->tx >= SHO_DIAG_WINDOW_US)
        d->state = SHO_EXPIRED;
}

static inline void sho_diag_interrupt(sho_diag_t *d, uint64_t now)
{
    sho_diag_expire(d, now);
    if (d->state == SHO_WATCHING || d->pending) d->state = SHO_INTERRUPTED;
}

static inline void sho_diag_event(sho_diag_t *d, shotrace_kind_t kind, uint32_t value,
                                  uint64_t now)
{
    if (kind == ST_AUTO_BEGIN) {
        *d = (sho_diag_t){.tx = now, .state = SHO_WATCHING, .pending = true};
        return;
    }
    if (now < d->tx) return;
    if (kind == ST_AUTO_END && d->pending) {
        d->pending = false;
        if (value != 0) *d = (sho_diag_t){.tx = d->tx, .state = SHO_TX_ERROR};
    }
    sho_diag_expire(d, now);
    if (d->state != SHO_WATCHING) return;
    switch (kind) {
    case ST_MANUAL_BEGIN: sho_diag_interrupt(d, now); break;
    case ST_COLLECTING:
        if (!d->ack && now - d->tx < SHO_DIAG_ACK_US) d->ack = now;
        break;
    case ST_HIST_START:
        if (d->hist) d->state = SHO_MISSED; // never substitute the next sweep
        else d->hist = now;
        break;
    case ST_COMMIT:
        if (d->hist) { d->commit = now; d->state = SHO_COMPLETE; }
        break;
    default: break;
    }
}

static inline sho_diag_t sho_diag_snapshot(sho_diag_t d, uint64_t now)
{
    // RX may run before the blocking OUT returns. Keep tentative data private
    // until USB confirms a successful transfer.
    if (d.pending) return (sho_diag_t){.tx = d.tx, .state = SHO_PENDING};
    sho_diag_expire(&d, now);
    return d;
}
