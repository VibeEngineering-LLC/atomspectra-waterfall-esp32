/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "vendor/aswf7/aswf7_resume.h"
#include "wf_v7_read.h"

#ifndef WF_V7_RCV_TMP
#define WF_V7_RCV_TMP "/storage/wf_rcv.tmp"
#endif
#define WF_V7_COPY_CHUNK 4096u

static const char *TAG = "wf_v7_recover";

static int sync_cb(FILE *stream, void *context)
{
    (void)context;
    if (fflush(stream) != 0)
        return -1;
    if (fsync(fileno(stream)) != 0)
        return -1;
    return 0;
}

static int truncate_cb(FILE *stream, uint64_t length, void *context)
{
    (void)context;
    if (fflush(stream) != 0)
        return -1;
    if (ftruncate(fileno(stream), (off_t)length) != 0)
        return -1;
    return 0;
}

/* Run aswf7_recover + close on path; 0 on success, non-zero otherwise. */
static int try_recover(const char *path,
                       aswf7_resume_state *history,
                       aswf7_scan_buffer *scratch)
{
    FILE *f = fopen(path, "r+b");
    if (f == NULL)
        return -100;

    aswf7_writer w;
    memset(&w, 0, sizeof(w));

    int rc = aswf7_recover(&w, f, history, scratch, sync_cb, truncate_cb, NULL);
    if (rc != ASWF7_OK) {
        fclose(f);
        return rc;
    }

    int rc_close = aswf7_close(&w);
    if (rc_close != ASWF7_OK) {
        aswf7_abort(&w);
        ESP_LOGW(TAG, "close failed path=%s rc=%d", path, rc_close);
        return rc_close;
    }

    return 0;
}

/* Strict-open a cleanly closed file and return its row count. */
static bool strict_count(const char *path,
                         aswf7_resume_state *history,
                         aswf7_scan_buffer *scratch,
                         uint64_t *count)
{
    FILE *f = fopen(path, "r+b");
    if (f == NULL)
        return false;

    aswf7_writer w;
    memset(&w, 0, sizeof(w));

    int rc = aswf7_resume(&w, f, history, scratch, sync_cb, NULL);
    if (rc != ASWF7_OK) {
        fclose(f);
        return false;
    }

    *count = w.count;
    aswf7_abort(&w);
    return true;
}

/* Copy the good prefix to a temp file, recover it, verify row count, rename. */
static bool salvage(const char *path,
                    aswf7_resume_state *history,
                    aswf7_scan_buffer *scratch)
{
    /* Remove a stale temp left by an earlier power loss. */
    unlink(WF_V7_RCV_TMP);

    FILE *src = fopen(path, "rb");
    if (src == NULL)
        return false;

    wf_v7_cursor_t c;
    if (!wf_v7_read_open(src, &c)) {
        fclose(src);
        return false;
    }

    long good = ftell(src);
    if (good < 0) {
        fclose(src);
        return false;
    }

    /* Walk rows until a clean stop or corruption. */
    int r;
    while ((r = wf_v7_read_next(src, &c, NULL, 0, NULL)) == 1) {
        good = ftell(src);
        if (good < 0)
            break;
    }

    if (good < 0) {
        fclose(src);
        return false;
    }

    /* Only salvage a torn tail: clean end, not completed, and something to cut. */
    if (!(r == 0 && !c.completed && (uint64_t)good < c.size)) {
        fclose(src);
        return false;
    }

    uint32_t rows = c.rows;

    uint8_t *buf = heap_caps_malloc(WF_V7_COPY_CHUNK,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        fclose(src);
        return false;
    }

    if (fseek(src, 0, SEEK_SET) != 0) {
        fclose(src);
        heap_caps_free(buf);
        return false;
    }

    FILE *tmp = fopen(WF_V7_RCV_TMP, "wb");
    if (tmp == NULL) {
        fclose(src);
        heap_caps_free(buf);
        return false;
    }

    /* Copy exactly 'good' bytes in bounded chunks. */
    bool copy_ok = true;
    size_t remaining = (size_t)good;
    while (remaining > 0 && copy_ok) {
        size_t chunk = remaining < (size_t)WF_V7_COPY_CHUNK
                     ? remaining : (size_t)WF_V7_COPY_CHUNK;
        if (fread(buf, 1, chunk, src) != chunk)
            copy_ok = false;
        else if (fwrite(buf, 1, chunk, tmp) != chunk)
            copy_ok = false;
        else
            remaining -= chunk;
    }

    if (copy_ok) {
        if (fflush(tmp) != 0)
            copy_ok = false;
        else if (fsync(fileno(tmp)) != 0)
            copy_ok = false;
    }

    int tmp_rc = fclose(tmp);
    fclose(src);
    if (!copy_ok || tmp_rc != 0) {
        heap_caps_free(buf);
        unlink(WF_V7_RCV_TMP);
        return false;
    }
    heap_caps_free(buf);

    /* Recover the truncated copy. */
    int rc = try_recover(WF_V7_RCV_TMP, history, scratch);
    if (rc != 0) {
        unlink(WF_V7_RCV_TMP);
        ESP_LOGW(TAG, "salvage recover failed path=%s rc=%d", path, rc);
        return false;
    }

    /* Verify the row count matches the original header. */
    uint64_t n = 0;
    if (!strict_count(WF_V7_RCV_TMP, history, scratch, &n)
        || n != (uint64_t)rows) {
        unlink(WF_V7_RCV_TMP);
        ESP_LOGW(TAG, "salvage verify failed path=%s rows=%u strict=%" PRIu64,
                 path, (unsigned)rows, n);
        return false;
    }

    /* Atomically replace the original. */
    if (rename(WF_V7_RCV_TMP, path) != 0) {
        unlink(WF_V7_RCV_TMP);
        ESP_LOGW(TAG, "salvage rename failed path=%s", path);
        return false;
    }

    ESP_LOGW(TAG, "salvaged torn tail path=%s rows=%u cut=%ld",
             path, (unsigned)rows, good);
    return true;
}

bool wf_v7_recover_file(const char *path)
{
    aswf7_resume_state *history =
        heap_caps_malloc(sizeof(*history), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (history == NULL)
        return false;

    aswf7_scan_buffer *scratch =
        heap_caps_malloc(sizeof(*scratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (scratch == NULL) {
        heap_caps_free(history);
        return false;
    }

    int rc = try_recover(path, history, scratch);
    bool ok = (rc == 0);

    if (!ok) {
        ESP_LOGW(TAG, "recover failed path=%s rc=%d", path, rc);
        if (rc != -100)
            ok = salvage(path, history, scratch);
    }

    heap_caps_free(history);
    heap_caps_free(scratch);
    return ok;
}
