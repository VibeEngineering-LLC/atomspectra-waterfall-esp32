/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "vendor/aswf7/aswf7_resume.h"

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

bool wf_v7_recover_file(const char *path)
{
    FILE *f = fopen(path, "r+b");
    if (f == NULL)
        return false;

    aswf7_resume_state *history =
        heap_caps_malloc(sizeof(*history), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (history == NULL) {
        fclose(f);
        return false;
    }

    aswf7_scan_buffer *scratch =
        heap_caps_malloc(sizeof(*scratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (scratch == NULL) {
        heap_caps_free(history);
        fclose(f);
        return false;
    }

    aswf7_writer w;
    memset(&w, 0, sizeof(w));

    int rc = aswf7_recover(&w, f, history, scratch, sync_cb, truncate_cb, NULL);
    if (rc != ASWF7_OK) {
        /* Caller still owns the stream. */
        fclose(f);
        heap_caps_free(history);
        heap_caps_free(scratch);
        ESP_LOGW(TAG, "recover failed path=%s rc=%d", path, rc);
        return false;
    }

    /* Writer keeps a pointer to history: free both only after close/abort. */
    int rc_close = aswf7_close(&w);
    if (rc_close != ASWF7_OK) {
        aswf7_abort(&w);
        ESP_LOGW(TAG, "close failed path=%s rc=%d", path, rc_close);
    }
    heap_caps_free(history);
    heap_caps_free(scratch);
    if (rc_close != ASWF7_OK) return false;

    return true;
}
