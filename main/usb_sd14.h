#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    uint32_t ftdi_oe, ftdi_pe, ftdi_fe, ftdi_fifo;
    uint32_t ftdi_status_only, ftdi_status_only_errors;
    uint64_t ftdi_last_error_us;
    uint32_t ftdi_last_error_mask, ftdi_last_error_flash_phase;
    uint32_t rx_cb_last_us, rx_cb_max_us;
    uint32_t rx_burst_gap_last_us, rx_burst_gap_max_us, rx_burst_gap_samples;
    uint32_t ftdi_last_error_gap_us;
} usb_sd14_diag_t;

// Entry-to-entry spacing of data callbacks following a full IN transfer.
// Short completions, keepalives and >=100 ms idle periods break the burst.
#define USB_SD14_IDLE_US 100000u
#define USB_SD14_IN_BYTES 1024u
static inline uint32_t usb_sd14_gap(usb_sd14_diag_t *d, uint64_t prev_full,
                                    uint64_t now, size_t len)
{
    uint64_t dt = now - prev_full;
    if (!prev_full || len <= 2 || dt >= USB_SD14_IDLE_US) return 0;
    d->rx_burst_gap_samples++;
    d->rx_burst_gap_last_us = (uint32_t)dt;
    if (dt > d->rx_burst_gap_max_us) d->rx_burst_gap_max_us = (uint32_t)dt;
    return (uint32_t)dt;
}

// Per-bit totals include status-only packets. Return true only for the
// historical counter: one flagged packet carrying payload, regardless of bits.
static inline bool usb_sd14_status(usb_sd14_diag_t *d, uint8_t status, bool only,
                                   uint64_t now, uint32_t phase, uint32_t gap)
{
    if (only) d->ftdi_status_only++;
    uint8_t mask = status & 0x8e;
    if (!mask) return false;
    if (only) d->ftdi_status_only_errors++;
    if (mask & 2) d->ftdi_oe++;
    if (mask & 4) d->ftdi_pe++;
    if (mask & 8) d->ftdi_fe++;
    if (mask & 128) d->ftdi_fifo++;
    d->ftdi_last_error_us = now;
    d->ftdi_last_error_mask = mask;
    d->ftdi_last_error_flash_phase = phase;
    d->ftdi_last_error_gap_us = gap;
    return !only;
}

// Format backwards in-place. Preserve the original trailing separator for
// short samples and reserve the last byte for the terminator.
static inline void usb_sd14_hex(char h[48], size_t n)
{
    static const char hex[] = "0123456789abcdef";
    if (n > 16) n = 16;
    h[n == 16 ? 47 : n * 3] = 0;
    while (n) {
        size_t i = --n;
        uint8_t b = (uint8_t)h[i];
        h[3*i] = hex[b >> 4];
        h[3*i+1] = hex[b & 15];
        if (i < 15) h[3*i+2] = ' ';
    }
}
