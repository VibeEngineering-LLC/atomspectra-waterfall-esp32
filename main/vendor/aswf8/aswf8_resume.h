/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef ASWF8_RESUME_H
#define ASWF8_RESUME_H

#include "aswf8_writer.h"
#include "aswf8_metadata.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Use the same settings in every translation unit. The I/O page does not
 * bound a record, a spectrum or a snapshot. Reuse bytes for cold append. */
#ifndef ASWF8_RESUME_CAP
#define ASWF8_RESUME_CAP 1024u
#endif
#if ASWF8_RESUME_CAP < 512
#error ASWF8_RESUME_CAP must fit one G64 group and small fixed fields
#endif
typedef struct {
    aswf8_meta metadata;
    uint8_t bytes[ASWF8_RESUME_CAP];
} aswf8_scan_buffer;

/* Cold-open a nonempty, strictly closed mask-31 recording. Use a fresh
 * writer, an existing binary r+b stream and exclusive access throughout.
 * No global state, file creation, header rewrite or sidecar. On failure
 * the caller still owns the stream. On success retain history (unmodified)
 * until the writer is discarded, including any continue_closed calls.
 * Scratch is required only during this call. All buffers must be distinct.
 * Use w->session and (uint32_t)(w->last_seq + 1u) to continue the last
 * session. Never use a duplicate pair, including after rollover. */
int aswf8_resume(aswf8_writer *w, FILE *stream, aswf8_resume_state *history,
                 aswf8_scan_buffer *scratch, aswf8_sync_fn sync, void *context);

/* As above, also accept interrupted recordings. No bytes change on open,
 * rejected input or abort before the first write. A complete row is kept
 * even if its CKP8 is missing. Only a proven partial suffix can be discarded,
 * at the first accepted write or close. Supply a platform truncate callback
 * on the SAME stream for this case (same context as sync). NULL disables
 * truncation and rejects files requiring it. Never fall back to creation. */
int aswf8_recover(aswf8_writer *w, FILE *stream, aswf8_resume_state *history,
                  aswf8_scan_buffer *scratch, aswf8_sync_fn sync,
                  aswf8_truncate_fn truncate_tail, void *context);

#ifdef __cplusplus
}
#endif
#endif
