#pragma once
/* Derived WFO8 blocks. Same slot, gap, overflow and duration rules as ASWA.
 * All integers on disk are LE (S3). Never modify an ASWF file. */
#include "wf_aggregate.h"
#include "wf_seg_rid.h"

typedef struct {
    wf_v7_cursor_t src;
    wf_agg_t agg;
    uint32_t crc, bytes, rows, packets;
    uint16_t row[8192], sum[8192];
    uint8_t encoded[20 + 3 * 8192];
} wfo_t;

static bool wfo_write(wfo_t *w, FILE *out, const void *p, size_t n) {
    if (n > 512*1024 - w->bytes || fwrite(p,1,n,out)!=n) return false;
    w->bytes += n;
    w->crc = ASWF7_CRC32(w->crc,p,n);
    return true;
}

static bool wfo_start(wfo_t *w, FILE *in, FILE *out, const uint8_t rid[16],
                      uint32_t step, uint32_t origin, uint32_t rows, uint32_t bytes) {
    uint8_t probe[WF_SEG_RID_PROBE], id[16];
    size_t n=fread(probe,1,sizeof probe,in);
    if (!step || step>604800/12 || !rows || !wf_seg_rid_parse(probe,n,id) ||
        memcmp(id,rid,16) || !wf_v7_read_open(in,&w->src) ||
        w->src.channels!=8192 || w->src.size!=bytes) return false;
    w->agg=(wf_agg_t){.sum=w->sum,.step=step,.span=12*step,.origin=origin};
    w->rows=rows;
    w->bytes=w->crc=w->packets=0;
    uint32_t hdr[]={0x384f4657,step,origin,rows};
    return wfo_write(w,out,hdr,sizeof hdr) && wfo_write(w,out,id,16);
}

static uint8_t *wfo_var(uint8_t *p, uint32_t x) {
    while(x>=128){*p++=(uint8_t)(x|128); x>>=7;}
    *p++=(uint8_t)x;
    return p;
}

static bool wfo_packet(wfo_t *w, FILE *out) {
    wf_agg_t *a=&w->agg;
    if (!a->count) return true;
    uint32_t h[]={a->count,wf_seg_end_sec(a->packet.end_ticks),
        wf_seg_dur_sec(a->packet.duration_us),a->packet.session,a->packet.seq};
    if (++w->packets>1024 || !h[1] || !h[2]) return false;
    memcpy(w->encoded,h,sizeof h);
    uint8_t *p=w->encoded+sizeof h;
    for (unsigned i=0;i<8192;) {
        unsigned v=w->sum[i++];
        if (!v) {
            unsigned start=i-1;
            while(i<8192 && !w->sum[i]) ++i;
            *p++=0;
            v=i-start;
        }
        p=wfo_var(p,v);
    }
    a->count=0;
    return wfo_write(w,out,w->encoded,(size_t)(p-w->encoded));
}

/* 0 = continue, 1 = verified closed file, -1 = reject. */
static int wfo_pump(wfo_t *w,FILE *in,FILE *out) {
    for (int i=0;i<24;++i) {
        wf_v7_record_t r;
        int rc=wf_v7_read_next(in,&w->src,w->row,8192,&r);
        if (rc!=1) {
            if (rc!=0 || !w->src.completed || w->rows!=w->src.rows ||
                !wfo_packet(w,out) || fwrite(&w->crc,4,1,out)!=1) return -1;
            return 1;
        }
        if ((w->agg.count>=12 || wf_agg_split(&w->agg,&r,w->row,8192)) &&
            !wfo_packet(w,out)) return -1;
        wf_agg_push(&w->agg,&r,w->row,8192);
    }
    return 0;
}
