#pragma once
/*
 * Native 8192-channel mask-31 segments produced by wf_v7_seg_json.
 * Caller owns the immutable source and a new, unpublished binary CSV.
 * Keep this context in PSRAM. No heap allocations or retained curve pointer.
 */
#include <inttypes.h>
#include "wf_v7_read.h"
#include "dosecurve_engine.h"

typedef struct {
    FILE *in, *out;
    wf_v7_cursor_t src;
    uint32_t rows, session, curve_crc;
    int result;
    const char *error;
    char serial[64], record_id[33];
    float weight[8192];
    uint16_t bins[8192];
} wf_dose_sidecar_t;

static inline int wf_dose_stop(wf_dose_sidecar_t *s,int result,const char *reason)
{
    s->error=reason;
    s->result=result;
    return result;
}

/* Accept only the compact header emitted by this firmware. In particular,
 * no key search inside JSON strings, duplicate keys, or CSV formula prefixes.
 * An absent serial remains empty for the caller's identity policy. */
static inline bool wf_dose_meta(wf_dose_sidecar_t *s,const char *json,
                                const dc_table_t *curve)
{
    static const char prefix[]="{\"kind\":\"segment\",\"source\":\"native\",\"record_id\":\"";
    static const char sn[]=",\"serial\":\"";
    static const char cal[]=",\"calibration\":[";
    if(strncmp(json,prefix,sizeof prefix-1))return false;
    const char *p=json+sizeof prefix-1;
    if(strspn(p,"0123456789abcdefABCDEF")!=32 || p[32]!='"')return false;
    memcpy(s->record_id,p,32);
    p+=33;
    if(!strncmp(p,sn,sizeof sn-1)){
        p+=sizeof sn-1;
        const char *safe="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
        size_t n=strspn(p,"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-");
        if(!n || n>=sizeof s->serial || !strchr(safe,*p) || p[n]!='"')return false;
        memcpy(s->serial,p,n);
        p+=n+1;
    }
    if(!strcmp(p,"}")){
        wf_dose_stop(s,-2,"calibration");
        return true;
    }
    if(strncmp(p,cal,sizeof cal-1))return false;
    p+=sizeof cal-1;
    double c[5]={0};
    unsigned n=0;
    for(;;){
        // Validate JSON number syntax before strtod (hex/NaN/etc. excluded).
        const char *first=p;
        if(*p=='-')p++;
        if(*p=='0')p++;
        else{
            size_t k=strspn(p,"0123456789");
            if(!k)return false;
            p+=k;
        }
        if(*p=='.'){
            size_t k=strspn(++p,"0123456789");
            if(!k)return false;
            p+=k;
        }
        if(*p=='e'||*p=='E'){
            p++;
            if(*p=='+'||*p=='-')p++;
            size_t k=strspn(p,"0123456789");
            if(!k)return false;
            p+=k;
        }
        char *end;
        double value=strtod(first,&end);
        if(end!=p || !isfinite(value) || n>=33)return false;
        if(n<5)c[n]=value;
        n++;
        if(*p!=',')break;
        p++;
    }
    if(strcmp(p,"]}"))return false;
    if(n<2 || n>5 || !dc_build(curve,c,(int)n-1,s->weight,8192)){
        wf_dose_stop(s,-2,"calibration");
    }
    return true;
}

static inline bool wf_dose_begin(wf_dose_sidecar_t *s,FILE *in,FILE *out,
                                 const dc_table_t *curve,uint32_t curve_crc)
{
    if(!s)return false;
    memset(s,0,sizeof *s);
    wf_dose_stop(s,-1,"header");
    if(!in || in==out || !curve || !curve->energy ||
       curve->n<2 || curve->n>DC_MAX || !curve_crc || curve->id!=curve_crc)return false;
    // Bound work before the scanner's CRC pass, even on a forged JSON length.
    uint8_t head[32];
    char json[768];
    if(fseek(in,0,SEEK_SET) || fread(head,1,32,in)!=32)return false;
    uint32_t n=aswf7_get_u32(head+8);
    if(!n || n>=sizeof json || fread(json,1,n,in)!=n || memchr(json,0,n))return false;
    json[n]=0;
    if(!wf_v7_read_open(in,&s->src) || s->src.channels!=8192 ||
       s->src.hdr_crc!=ASWF7_CRC32(ASWF7_CRC32(0,head,28),json,n))return false;
    s->in=in;
    s->out=out;
    s->curve_crc=curve_crc;
    if(!wf_dose_meta(s,json,curve))return false;
    if(s->result!=-2)wf_dose_stop(s,0,"");
    return true;
}

// A fixed-width line is finalized only after validating the final checkpoint.
static inline bool wf_dose_tag(wf_dose_sidecar_t *s,uint32_t bytes){
    return fprintf(s->out,"# curve_crc32: %08" PRIx32 " aswf_header: %08" PRIx32
                   " aswf_bytes: %016" PRIx64 " csv_bytes: %08" PRIx32 "\n",
                   s->curve_crc,s->src.hdr_crc,(uint64_t)s->src.size,bytes)>0;
}

/* Exactly one source row at most per call. 0: continue, 1: complete,
 * -2: no usable segment calibration, -1: format or I/O failure.
 * Only 1 permits publication, and only after successful flush/sync/close.
 */
static inline int wf_dose_step(wf_dose_sidecar_t *s)
{
    if(!s)return -1;
    if(s->result)return s->result;
    if(!s->in || !s->out)return wf_dose_stop(s,-1,"stream");
    wf_v7_record_t r;
    int rc=wf_v7_read_next(s->in,&s->src,s->bins,8192,&r);
    if(rc<0 || ferror(s->in))return wf_dose_stop(s,-1,"row");
    if(!rc){
        if(!s->rows || !s->src.completed || s->rows!=s->src.rows ||
           fgetc(s->in)!=EOF || ferror(s->in))return wf_dose_stop(s,-1,"closure");
        long bytes=ftell(s->out);
        if(bytes<=0 || (uint64_t)bytes>UINT32_MAX || fseek(s->out,0,SEEK_SET) ||
           !wf_dose_tag(s,(uint32_t)bytes) || fseek(s->out,bytes,SEEK_SET))
            return wf_dose_stop(s,-1,"finalize");
        return ferror(s->out)?wf_dose_stop(s,-1,"write"):wf_dose_stop(s,1,"");
    }
    if(!s->rows){
        s->session=r.session;
        if(!wf_dose_tag(s,0) || fputs(
            "record_id,serial,session,seq,row_index,end_ticks,duration_us,counts,h10_uSv_h\n",
            s->out)<0)return wf_dose_stop(s,-1,"write");
    }
    uint64_t counts=0;
    double sum=0;
    for(unsigned i=0;i<8192;i++){
        uint16_t k=s->bins[i];
        counts+=k;
        if(k)sum+=(double)s->weight[i]*k;
    }
    char rate[40]="";
    if(r.duration_us){
        double h=sum*1000000.0/(double)r.duration_us;
        if(!isfinite(h) || h<0)return wf_dose_stop(s,-1,"range");
        int n=snprintf(rate,sizeof rate,"%.17g",h);
        if(n<1 || (size_t)n>=sizeof rate)return wf_dose_stop(s,-1,"number");
    }
    if(fprintf(s->out,"%s,%s,%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRId64
               ",%" PRIu64 ",%" PRIu64 ",%s\n",s->record_id,s->serial,r.session,
               r.seq,s->rows,r.end_ticks,r.duration_us,counts,rate)<0 || ferror(s->out))
        return wf_dose_stop(s,-1,"write");
    s->rows++;
    return 0;
}
