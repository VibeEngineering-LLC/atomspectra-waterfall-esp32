#pragma once
#include "vendor/aswf7/aswf7_writer.h"
#include <stdbool.h>
/* Build-time size cap includes final STA7/CKP7. RAW16 at8192 channels fits. */
#ifndef WF_SEG_MAX_BYTES
#define WF_SEG_MAX_BYTES (1024u * 1024u)
#endif
#if WF_SEG_MAX_BYTES < 32768
#error WF_SEG_MAX_BYTES must fit a complete RAW16 row and closure
#endif
#define WF_V7_WORK_BYTES (8192u * 2u + 168u)
bool wf_v7_rotate_before(const aswf7_writer *w, uint32_t payload_len, uint64_t limit);
uint64_t wf_v7_effective_free(uint64_t total, uint64_t used, uint64_t duplicated_open_bytes);
/* A row is successful only after BOTH append and per-row durable sync. */
int wf_v7_append_sync(aswf7_writer *w, const aswf7_row *row, uint8_t *work, size_t cap);
