#pragma once
#include "vendor/aswf8/aswf8_writer.h"
#include <stdbool.h>
/* Build-time size cap includes final STA8/CKP8. RAW16 at8192 channels fits. */
#ifndef WF_SEG_MAX_BYTES
#define WF_SEG_MAX_BYTES (1024u * 1024u)
#endif
#if WF_SEG_MAX_BYTES < 32768
#error WF_SEG_MAX_BYTES must fit a complete RAW16 row and closure
#endif
#define WF_V7_WORK_BYTES (8192u * 2u + 176u)
/* Row encoder: G64 (code 64) when strictly shorter than RAW16, otherwise RAW16 (code 2).
 * out holds WF_V7_PACK_BYTES(n): the G64 attempt stops before it reaches 2n bytes. */
#define WF_V7_G64_GROUP_MAX 257u
#define WF_V7_PACK_BYTES(n) (2u * (uint32_t)(n) + WF_V7_G64_GROUP_MAX)
uint32_t wf_v7_pack_row(const uint16_t *v, uint32_t n, uint8_t *out, size_t cap, uint8_t *code);
bool wf_v8_rotate_before(const aswf8_writer *w, uint32_t payload_len, uint64_t limit);
uint64_t wf_v7_effective_free(uint64_t total, uint64_t used, uint64_t duplicated_open_bytes);
extern uint64_t wf_v7_append_us, wf_v7_sync_us; /* last row, microseconds */
bool wf_v8_recover_file(const char *path);
bool wf_v7_recover_file(const char *path);
/* A row is successful only after BOTH append and per-row durable sync. */
int wf_v8_append_sync(aswf8_writer *w, const aswf8_row *row, uint8_t tag, float dose, uint8_t *work, size_t cap);

#ifndef ESP_PLATFORM
#include "vendor/aswf7/aswf7_writer.h"
bool wf_v7_rotate_before(const aswf7_writer *w, uint32_t payload_len, uint64_t limit);
int wf_v7_append_sync(aswf7_writer *w, const aswf7_row *row, uint8_t *work, size_t cap);
#endif
