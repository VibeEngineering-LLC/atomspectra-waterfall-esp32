#include "wf_v7_store.h"
#include "wf_v7_read.h"
#include "wf_export_plan.h"
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #expr); exit(1); \
} } while (0)

typedef struct { unsigned calls; bool fail; } sync_probe_t;

static int test_sync(FILE *file, void *p)
{
    (void)file;
    sync_probe_t *probe = p;
    probe->calls++;
    return probe->fail ? -1 : 0;
}

static void start(aswf8_writer *w, const char *name, uint32_t channels, sync_probe_t *probe)
{
    uint8_t fixture_id[16] = {0x51};
    FILE *file = fopen(name, "w+b");
    CHECK(file);
    CHECK(!aswf8_create_native(w, file, channels, ASWF8_MASK_APPEND, fixture_id,
                               test_sync, probe));
}

static void append(aswf8_writer *w, uint32_t sequence, sync_probe_t *probe)
{
    size_t payload_len = 2u * w->channels;
    uint8_t *payload = calloc(payload_len, 1), *work = malloc(WF_V7_WORK_BYTES);
    CHECK(payload && work);
    payload[2] = 17;
    aswf8_row row = {INT64_C(100000000) + INT64_C(50000000)*sequence, 5000000, 42,
                     sequence, 2, payload, (uint32_t)payload_len};
    unsigned calls = probe->calls;
    int rc = wf_v8_append_sync(w, &row, 12, 0.125f, work, WF_V7_WORK_BYTES);
    CHECK(probe->calls > calls);
    CHECK(rc == (probe->fail ? ASWF8_E_SYNC : ASWF8_OK));
    free(payload);
    free(work);
}

static void rotation(void)
{
    aswf8_writer writer = {0};
    sync_probe_t probe = {0};
    start(&writer, "large-first.aswf", 8192, &probe);
    uint32_t rows = 0;
    while (!wf_v8_rotate_before(&writer, 16384, WF_SEG_MAX_BYTES)) {
        CHECK(rows < 100);
        append(&writer, rows++, &probe);
    }
    CHECK(rows == 63);
    CHECK(!aswf8_close(&writer));
    FILE *f = fopen("large-first.aswf", "rb");
    CHECK(f && !fseek(f, 0, SEEK_END) && ftell(f) <= WF_SEG_MAX_BYTES);
    CHECK(!fclose(f));
    start(&writer, "large-next.aswf", 8192, &probe);
    append(&writer, rows, &probe);
    CHECK(!aswf8_close(&writer));
}

static void reboot(void)
{
    aswf8_writer writer = {0};
    sync_probe_t probe = {0};
    start(&writer, "interrupted.aswf", 8, &probe);
    for (uint32_t i = 0; i < 258; ++i) append(&writer, i, &probe);
    CHECK(fwrite("ROW8\x40", 1, 5, writer.f) == 5);
    aswf8_abort(&writer);
    FILE *f = fopen("interrupted.aswf", "rb");
    wf_v7_cursor_t cursor;
    CHECK(f && wf_v7_read_open(f, &cursor));
    uint64_t bytes = cursor.size;
    int rc;
    while ((rc = wf_v7_read_next(f, &cursor, NULL, 0, NULL)) > 0) {}
    CHECK(rc == 0 && cursor.rows == 258 && !cursor.completed);
    CHECK(!fclose(f));
    start(&writer, "new-session.aswf", 8, &probe);
    append(&writer, 0, &probe);
    CHECK(!aswf8_close(&writer));
    f = fopen("interrupted.aswf", "rb");
    CHECK(f && !fseek(f, 0, SEEK_END) && (uint64_t)ftell(f) == bytes);
    CHECK(!fclose(f));
}

static void mixed(void)
{
    const char legacy[] = "{\"version\":6,\"row_stride\":16426,\"interval_sec\":5}";
    FILE *old = fopen("old.aswf", "w+b");
    CHECK(old && fwrite("ASWF", 1, 4, old) == 4);
    uint8_t bytes[4];
    aswf8_put_u32(bytes, sizeof legacy - 1);
    CHECK(fwrite(bytes, 1, 4, old) == 4);
    CHECK(fwrite(legacy, 1, sizeof legacy - 1, old) == sizeof legacy - 1);
    CHECK(!fflush(old));
    wf_v7_cursor_t cursor;
    CHECK(!wf_v7_read_open(old, &cursor));
    wf_seg_hdr_info_t info;
    wf_seg_hdr_parse(legacy, &info);
    CHECK(info.version == 6 && info.stride == 16426 && info.interval_sec == 5);
    CHECK(!fclose(old));

    aswf8_writer writer = {0};
    sync_probe_t probe = {0};
    start(&writer, "closed.aswf", 8, &probe);
    for (uint32_t i = 0; i < 260; ++i) append(&writer, i, &probe);
    CHECK(!aswf8_close(&writer));
    FILE *f = fopen("closed.aswf", "rb");
    CHECK(f && wf_v7_read_open(f, &cursor));
    uint16_t counts[8];
    wf_v7_record_t row;
    for (unsigned i = 0; i < 260; i++) {
        CHECK(wf_v7_read_next(f, &cursor, counts, 8, &row) == 1);
        CHECK(counts[0] == 0 && counts[1] == 17 && row.session == 42 &&
              row.seq == i && row.duration_us == 5000000);
    }
    CHECK(wf_v7_read_next(f, &cursor, NULL, 0, NULL) == 0 && cursor.completed);
    CHECK(!fclose(f));
}

static void space(void)
{
    CHECK(wf_v7_effective_free(2000, 1900, 300) == 400);
    CHECK(wf_v7_effective_free(2000, 2000, 0) == 0);
    CHECK(wf_v7_effective_free(2000, 2200, 100) == 0);
    CHECK(wf_v7_effective_free(2000, 100, 300) == 2000);
}

static void sync_error(void)
{
    aswf8_writer writer = {0};
    sync_probe_t probe = {0};
    start(&writer, "sync-error.aswf", 8, &probe);
    append(&writer, 0, &probe);
    probe.fail = true;
    append(&writer, 1, &probe);
    CHECK(writer.broken);
    aswf8_abort(&writer);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "rotation")) rotation();
    else if (!strcmp(argv[1], "reboot")) reboot();
    else if (!strcmp(argv[1], "mixed")) mixed();
    else if (!strcmp(argv[1], "space")) space();
    else if (!strcmp(argv[1], "sync")) sync_error();
    else return 2;
}
