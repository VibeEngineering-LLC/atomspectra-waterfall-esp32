/* test_wf_history.c — host test of wf_history.h (GNU11, Linux, gcc) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include "wf_v7_store.h"
#include "wf_history.h"   /* pulls in wf_v7_read.h */

/* ---- heap shim for the firmware API ---- */
void *heap_caps_malloc(size_t n, uint32_t caps){(void)caps;return malloc(n);}
void *heap_caps_realloc(void *p,size_t n,uint32_t caps){(void)caps;return realloc(p,n);}
void heap_caps_free(void *p){free(p);}

#define CHECK(e) do{ if(!(e)){fprintf(stderr,"FAIL %s:%d %s\n",__FILE__,__LINE__,#e);exit(1);} }while(0)
#define CH 8192

/* ---- collected rows (globals) ---- */
static uint16_t *g_out;            /* 600 * CH values */
static wf_v7_record_t g_rec[600];
static uint32_t g_cnt;

/* emit callback: append one row to globals */
static bool collect(void *ctx, const wf_v7_record_t *r, const uint16_t *row){
    (void)ctx;
    CHECK(g_cnt < 600);
    memcpy(g_out + g_cnt * CH, row, (size_t)CH * sizeof(uint16_t));
    g_rec[g_cnt] = *r;
    g_cnt++;
    return true;
}

/* helper: build req, call wf_hist_run, verify planned == collected */
static uint32_t run(const char *dir, wf_hist_seg_t *segs, uint32_t n,
                    uint32_t want, bool skip, uint32_t sess, uint32_t first){
    g_cnt = 0;
    static uint16_t *sbuf = NULL;   /* one-time heap buffer */
    if(!sbuf) sbuf = malloc((size_t)CH * sizeof(uint16_t));
    CHECK(sbuf != NULL);

    wf_hist_req_t q;
    memset(&q, 0, sizeof q);
    q.dir         = dir;
    q.channels    = CH;
    q.want        = want;
    q.skip_ring   = skip;
    q.cur_session = sess;
    q.ring_first  = first;
    q.buf         = sbuf;
    static uint16_t work[WF_HIST_WORK_N];
    q.work        = work;
    q.pin         = NULL;
    q.unpin       = NULL;
    q.emit        = collect;
    q.ctx         = NULL;

    uint32_t result = wf_hist_run(&q, segs, n, NULL);
    CHECK(result == g_cnt);
    return result;
}

/* read every valid row of a .aswf file into dst / rec */
static uint32_t read_all(const char *path, uint16_t *dst, wf_v7_record_t *rec, uint32_t max){
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    wf_v7_cursor_t cur;
    CHECK(wf_v7_read_open(f, &cur));
    uint32_t cnt = 0;
    uint16_t buf[CH];
    wf_v7_record_t r;
    while(cnt < max){
        int rc = wf_v7_read_next(f, &cur, buf, (size_t)CH, &r);
        if(rc != 1) break;
        memcpy(dst + (size_t)cnt * CH, buf, (size_t)CH * sizeof(uint16_t));
        rec[cnt] = r;
        cnt++;
    }
    fclose(f);
    return cnt;
}

/* writer sync callback */
static int t_sync(FILE *f, void *c){(void)c;return fflush(f)?-1:0;}

/* simple whole-file copy */
static void copy_file(const char *src, const char *dst){
    FILE *fs = fopen(src,"rb"); CHECK(fs!=NULL);
    FILE *fd = fopen(dst,"wb"); CHECK(fd!=NULL);
    uint8_t b[4096]; size_t n;
    while((n=fread(b,1,sizeof b,fs))>0) fwrite(b,1,n,fd);
    fclose(fs); fclose(fd);
}

int main(int argc, char **argv){
    CHECK(argc == 2);
    const char *dir = argv[1];

    /* working sub-directory */
    CHECK(system("rm -rf h && mkdir h") == 0);

    /* ---- step 1: copy files, load reference ---- */
    char src4[512], src5[512];
    snprintf(src4,sizeof src4,"%s/seg_03304.aswf",dir);
    snprintf(src5,sizeof src5,"%s/seg_03305.aswf",dir);
    copy_file(src4,"h/seg_03304.aswf");
    copy_file(src5,"h/seg_03305.aswf");

    g_out = malloc(600u * CH * sizeof(uint16_t)); CHECK(g_out);

    uint16_t *ref = malloc(64u * CH * sizeof(uint16_t)); CHECK(ref);
    wf_v7_record_t refrec[64];
    uint32_t nref = read_all("h/seg_03305.aswf", ref, refrec, 64);
    CHECK(nref == 11);

    /* read header JSON for later writer use */
    FILE *hf = fopen("h/seg_03305.aswf","rb"); CHECK(hf);
    uint8_t h4[4];
    CHECK(fseek(hf,8,SEEK_SET)==0);
    CHECK(fread(h4,1,4,hf)==4);
    uint32_t json_len = (uint32_t)h4[0]|((uint32_t)h4[1]<<8)|((uint32_t)h4[2]<<16)|((uint32_t)h4[3]<<24);
    CHECK(json_len < 4096);
    char *json = malloc(4096); CHECK(json);
    CHECK(fseek(hf,32,SEEK_SET)==0);
    CHECK(fread(json,1,json_len,hf)==json_len);
    json[json_len]='\0';
    fclose(hf);

    /* ---- step 2: reboot (all 11 rows) ---- */
    {
        wf_hist_seg_t segs[2]={{3304,7},{3305,7}};
        run("h",segs,2,256,false,0,0);
        CHECK(g_cnt==11);
        for(uint32_t i=0;i<11;i++){
            CHECK(memcmp(g_out+i*CH, ref+i*CH, (size_t)CH*2)==0);
            CHECK(g_rec[i].seq==refrec[i].seq && g_rec[i].end_ticks==refrec[i].end_ticks);
        }
        for(uint32_t i=1;i<11;i++) CHECK(g_rec[i].end_ticks>g_rec[i-1].end_ticks);
        printf("reboot: rows=11 channels_equal=11 time_increasing=1\n");
    }

    /* ---- step 3: newest 4 ---- */
    {
        wf_hist_seg_t segs[2]={{3304,7},{3305,7}};
        run("h",segs,2,4,false,0,0);
        CHECK(g_cnt==4);
        for(uint32_t i=0;i<4;i++)
            CHECK(memcmp(g_out+i*CH, ref+(7+i)*CH, (size_t)CH*2)==0);
        printf("newest4: rows=4 first_seq=%"PRIu32"\n", g_rec[0].seq);
    }

    /* ---- step 4: dedup ring (skip rows >= ring_first) ---- */
    {
        wf_hist_seg_t segs[2]={{3304,7},{3305,7}};
        run("h",segs,2,256,true,refrec[0].session,refrec[6].seq);
        CHECK(g_cnt==6);
        for(uint32_t i=0;i<6;i++)
            CHECK(memcmp(g_out+i*CH, ref+i*CH, (size_t)CH*2)==0);
        printf("dedup: rows=6\n");
    }

    /* ---- step 5: G64 next file (unsorted seg list) ---- */
    {
        FILE *f6 = fopen("h/seg_03306.aswf","w+b"); CHECK(f6);
        aswf7_writer w; memset(&w,0,sizeof w);
        CHECK(aswf7_create(&w,f6,(const uint8_t *)json,json_len,CH,ASWF7_MASK_APPEND,t_sync,NULL)==0);

        uint8_t *packed = malloc(WF_V7_PACK_BYTES(CH)); CHECK(packed);
        uint8_t *work   = malloc(WF_V7_WORK_BYTES);     CHECK(work);

        for(uint32_t k=0;k<5;k++){
            uint32_t si = k % 11;
            uint8_t code;
            uint32_t plen = wf_v7_pack_row(ref+si*CH, CH, packed, WF_V7_PACK_BYTES(CH), &code);
            CHECK(code == 64);
            aswf7_row row; memset(&row,0,sizeof row);
            row.t          = refrec[10].end_ticks + (int64_t)(k+1)*INT64_C(6000000000);
            row.d_us       = 600000000;
            row.session    = refrec[10].session + 1;
            row.seq        = k;
            row.code       = code;
            row.payload    = packed;
            row.payload_len= plen;
            CHECK(wf_v7_append_sync(&w,&row,work,WF_V7_WORK_BYTES)==0);
        }
        CHECK(aswf7_close(&w)==0);   /* close owns and closes f6 */
        free(packed); free(work);

        /* unsorted on purpose */
        wf_hist_seg_t segs[3]={{3305,7},{3306,7},{3304,7}};
        run("h",segs,3,8,false,0,0);
        CHECK(g_cnt==8);
        for(uint32_t i=0;i<3;i++)
            CHECK(memcmp(g_out+i*CH, ref+(8+i)*CH, (size_t)CH*2)==0);
        for(uint32_t i=3;i<8;i++){
            uint32_t k=i-3, si=k%11;
            CHECK(memcmp(g_out+i*CH, ref+si*CH, (size_t)CH*2)==0);
        }
        for(uint32_t i=1;i<8;i++) CHECK(g_rec[i].end_ticks>g_rec[i-1].end_ticks);
        printf("files: rows=8 boundary_time_increasing=1\n");
    }

    /* ---- step 6: damaged file (flip byte in 4th row) ---- */
    {
        copy_file("h/seg_03305.aswf","h/seg_03307.aswf");
        FILE *fd = fopen("h/seg_03307.aswf","r+b"); CHECK(fd);
        fseek(fd,0,SEEK_END); long fsize=ftell(fd); fseek(fd,0,SEEK_SET);
        uint8_t *fdata=malloc((size_t)fsize); CHECK(fdata);
        CHECK(fread(fdata,1,(size_t)fsize,fd)==(size_t)fsize);

        /* find 4th "ROW7" tag after offset 32 */
        uint32_t tc=0, toff=0;
        for(long off=32;off+4<=fsize;off++){
            if(memcmp(fdata+off,"ROW7",4)==0){
                tc++;
                if(tc==4){toff=(uint32_t)off;break;}
            }
        }
        CHECK(tc==4);
        fdata[toff+100] ^= 0xFF;   /* corrupt payload byte */

        fseek(fd,0,SEEK_SET);
        CHECK(fwrite(fdata,1,(size_t)fsize,fd)==(size_t)fsize);
        fclose(fd); free(fdata);

        wf_hist_seg_t segs[1]={{3307,7}};
        run("h",segs,1,256,false,0,0);
        CHECK(g_cnt==3);
        for(uint32_t i=0;i<3;i++)
            CHECK(memcmp(g_out+i*CH, ref+i*CH, (size_t)CH*2)==0);
        printf("damaged: rows=3\n");
    }

    /* ---- step 7: clear (n=0 and old format) ---- */
    {
        wf_hist_seg_t s0[1]={{3305,7}};
        CHECK(run("h",s0,0,256,false,0,0)==0);
        wf_hist_seg_t s6[1]={{3305,6}};
        CHECK(run("h",s6,1,256,false,0,0)==0);
        printf("clear: rows=0\n");
    }

    /* ---- step 8 (1.2.45, audit F4/F5): one segment, resume point, every n-th row ---- */
    {
        CHECK(system("rm -rf h2 && mkdir h2") == 0);
        copy_file(src5, "h2/seg_03305.aswf");
        static uint16_t sbuf2[CH];
        wf_hist_req_t q;
        memset(&q, 0, sizeof q);
        q.dir = "h2"; q.channels = CH; q.buf = sbuf2; q.emit = collect;
        wf_hist_resume_t *rs = wf_hist_resume();
        rs->ok = false;
        q.want = 4; g_cnt = 0;
        CHECK(wf_hist_seg(&q, 3305, 0, 1) == 4);
        uint32_t w0 = rs->walked;
        q.want = 256;
        CHECK(wf_hist_seg(&q, 3305, 4, 1) == 7);
        CHECK(rs->walked - w0 == 7);              /* resumed at row 4: rows 0..3 are not walked again */
        CHECK(g_cnt == 11);
        for (uint32_t i = 0; i < 11; i++)
            CHECK(memcmp(g_out + i * CH, ref + i * CH, (size_t)CH * 2) == 0 && g_rec[i].seq == refrec[i].seq);
        g_cnt = 0;
        CHECK(wf_hist_seg(&q, 3305, 1, 3) == 4);  /* rows 1, 4, 7, 10 */
        for (uint32_t i = 0; i < 4; i++)
            CHECK(g_rec[i].seq == refrec[1 + 3 * i].seq && memcmp(g_out + i * CH, ref + (1 + 3 * i) * CH, (size_t)CH * 2) == 0);
        printf("seg: resume and every: ok\n");
    }
    printf("PASS history\n");
    free(ref); free(json); free(g_out);
    return 0;
}
