#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include <dirent.h>
#include <sys/stat.h>
#include "wf_v7_store.h"
#include "wf_history.h"
#include "wf_seg_info.h"
#include "wf_seg_list.h"

void *heap_caps_malloc(size_t n, uint32_t caps){(void)caps;return malloc(n);}
void *heap_caps_realloc(void *p,size_t n,uint32_t caps){(void)caps;return realloc(p,n);}
void heap_caps_free(void *p){free(p);}

#define CH 8192

static void put32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)(v & 0xFFu);
    b[1] = (uint8_t)((v >> 8) & 0xFFu);
    b[2] = (uint8_t)((v >> 16) & 0xFFu);
    b[3] = (uint8_t)((v >> 24) & 0xFFu);
}

struct hist_ctx {
    FILE *out;
    uint32_t n;
};

static bool emit_cb(void *cx, const wf_v7_record_t *rec, const uint16_t *row)
{
    struct hist_ctx *ctx = (struct hist_ctx *)cx;
    uint8_t hdr[16];
    put32(hdr + 0,  wf_seg_end_sec(rec->end_ticks));
    put32(hdr + 4,  wf_seg_dur_sec(rec->duration_us));
    put32(hdr + 8,  rec->session);
    put32(hdr + 12, rec->seq);
    if (fwrite(hdr, 1, 16, ctx->out) != 16)
        return false;
    if (fwrite(row, sizeof(uint16_t), CH, ctx->out) != (size_t)CH)
        return false;
    ctx->n++;
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: wf_seg_dump <in-dir> <out-dir>\n");
        return 2;
    }
    const char *in  = argv[1];
    const char *out = argv[2];

    struct stat st_o;
    if (stat(out, &st_o) != 0 || !S_ISDIR(st_o.st_mode)) {
        fprintf(stderr, "out-dir %s missing or not a dir\n", out);
        return 2;
    }

    /* ---- step 1: collect indices ---- */
    uint32_t indices[256];
    uint32_t nidx = 0;
    DIR *d = opendir(in);
    if (!d) {
        fprintf(stderr, "cannot open dir %s\n", in);
        return 2;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (nidx >= 256) break;
        uint32_t idx;
        if (sscanf(e->d_name, "seg_%u.aswf", &idx) != 1)
            continue;
        char chk[32];
        snprintf(chk, sizeof chk, "seg_%05u.aswf", idx);
        if (strcmp(chk, e->d_name) != 0)
            continue;
        indices[nidx++] = idx;
    }
    closedir(d);

    /* insertion sort ascending */
    for (uint32_t i = 1; i < nidx; i++) {
        uint32_t key = indices[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && indices[(uint32_t)j] > key) {
            indices[(uint32_t)j + 1] = indices[(uint32_t)j];
            j--;
        }
        indices[(uint32_t)j + 1] = key;
    }

    /* ---- step 2: build regs ---- */
    wf_seg_reg_t regs[256];
    uint32_t nr = 0;

    for (uint32_t ii = 0; ii < nidx; ii++) {
        uint32_t idx = indices[ii];
        wf_seg_reg_t r;
        memset(&r, 0, sizeof r);

        char path[4096];
        snprintf(path, sizeof path, "%s/seg_%05u.aswf", in, idx);

        struct stat st;
        if (stat(path, &st) != 0) {
            fprintf(stderr, "skip %" PRIu32 ": stat\n", idx);
            continue;
        }
        r.bytes = st.st_size;

        FILE *f = fopen(path, "rb");
        if (!f) {
            fprintf(stderr, "skip %" PRIu32 ": fopen\n", idx);
            continue;
        }

        char magic[4];
        if (fread(magic, 1, 4, f) != 4 || memcmp(magic, "ASW7", 4) != 0) {
            fprintf(stderr, "skip %" PRIu32 ": not ASW7\n", idx);
            fclose(f);
            continue;
        }

        rewind(f);
        wf_v7_cursor_t c;
        if (!wf_v7_read_open(f, &c)) {
            fprintf(stderr, "skip %" PRIu32 ": read_open\n", idx);
            fclose(f);
            continue;
        }
        if (c.channels != (uint32_t)CH) {
            fprintf(stderr, "skip %" PRIu32 ": channels %" PRIu32 "\n", idx, c.channels);
            fclose(f);
            continue;
        }

        wf_seg_info_t info;
        wf_seg_info_reset(&info);
        wf_v7_record_t row;
        int64_t started = 0;

        while (wf_v7_read_next(f, &c, NULL, 0, &row) == 1) {
            wf_seg_info_row(&info, row.end_ticks, row.duration_us, row.session, row.seq, 0);
            if (c.rows == 1) {
                if (row.end_ticks != INT64_MIN &&
                    row.end_ticks >= (int64_t)(row.duration_us * 10u)) {
                    started = (row.end_ticks - (int64_t)(row.duration_us * 10u)) / INT64_C(10000000);
                }
            }
        }
        fclose(f);

        r.idx        = idx;
        r.seg_seq    = idx;
        r.started_at = started;
        r.rows       = c.rows;
        r.finalized  = true;
        r.format     = 7;
        r.clean      = c.completed ? 1 : 2;
        r.fin_err    = c.completed ? 0 : 0x40;
        r.valid      = true;
        r.session    = info.session;
        r.first_seq  = info.first_seq;
        r.t_first    = info.t_first;
        r.t_last     = info.t_last;
        r.step       = info.step;

        printf("seg %05" PRIu32 " rows=%" PRIu32
               " session=%08" PRIx32
               " first_seq=%" PRIu32
               " t_first=%" PRIu32
               " t_last=%" PRIu32
               " step=%" PRIu32
               " completed=%d\n",
               idx, r.rows, r.session,
               r.first_seq, r.t_first, r.t_last, r.step,
               (int)c.completed);

        regs[nr++] = r;
    }

    /* ---- step 3: segments.json ---- */
    char segpath[4096];
    snprintf(segpath, sizeof segpath, "%s/segments.json", out);
    FILE *sf = fopen(segpath, "wb");
    if (!sf) {
        fprintf(stderr, "cannot open %s\n", segpath);
        return 2;
    }
    if (fputs("[", sf) == EOF) {
        fprintf(stderr, "write error\n");
        fclose(sf);
        return 2;
    }
    for (uint32_t i = 0; i < nr; i++) {
        char line[WF_SEG_LIST_LINE];
        int n = wf_seg_list_line(line, sizeof line, &regs[i], i == 0);
        if (n < 0) {
            fprintf(stderr, "wf_seg_list_line failed\n");
            fclose(sf);
            return 2;
        }
        if (fwrite(line, 1, (size_t)n, sf) != (size_t)n) {
            fprintf(stderr, "write error\n");
            fclose(sf);
            return 2;
        }
    }
    if (fputs("]", sf) == EOF) {
        fprintf(stderr, "write error\n");
        fclose(sf);
        return 2;
    }
    fclose(sf);

    /* ---- step 4: history portions ---- */
    uint16_t *rowbuf = (uint16_t *)malloc((size_t)CH * sizeof(uint16_t));
    if (!rowbuf) {
        fprintf(stderr, "alloc failed\n");
        return 2;
    }

    for (uint32_t ii = 0; ii < nr; ii++) {
        uint32_t idx = regs[ii].idx;
        for (uint32_t skip = 0; ; skip += 256) {
            char hpath[4096];
            snprintf(hpath, sizeof hpath, "%s/hist_%05u_%u.bin", out, idx, skip);
            FILE *hf = fopen(hpath, "wb");
            if (!hf) {
                fprintf(stderr, "cannot open %s\n", hpath);
                free(rowbuf);
                return 2;
            }

            uint8_t hdr[12];
            memcpy(hdr, "ASWH", 4);
            put32(hdr + 4, (uint32_t)CH);
            put32(hdr + 8, 256);
            if (fwrite(hdr, 1, 12, hf) != 12) {
                fprintf(stderr, "write error\n");
                fclose(hf);
                free(rowbuf);
                return 2;
            }

            struct hist_ctx ctx;
            ctx.out = hf;
            ctx.n   = 0;

            wf_hist_req_t q;
            memset(&q, 0, sizeof q);
            q.dir       = in;
            q.channels  = (uint32_t)CH;
            q.want      = 256;
            q.skip_ring = false;
            q.buf       = rowbuf;
            q.emit      = emit_cb;
            q.ctx       = &ctx;
            /* q.pin / q.unpin already NULL from memset */

            uint32_t got = wf_hist_seg(&q, idx, skip, 1);
            fclose(hf);

            printf("hist %05" PRIu32 " skip=%" PRIu32 " rows=%" PRIu32 "\n",
                   idx, skip, got);

            if (got < 256) {
                if (got == 0 && skip > 0)
                    remove(hpath);
                break;
            }
        }
    }

    free(rowbuf);
    return 0;
}
