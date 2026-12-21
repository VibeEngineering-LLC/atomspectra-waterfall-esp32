#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>
#include <errno.h>

#define DC_MAX 512
#define DC_DEFAULT_TOP_KEV 3000.0
#define DC_EDGE_TOP_KEV 4780.25894951
typedef struct {
    double x[DC_MAX], h[DC_MAX]; // keV, H*(10), or legacy channel, factor
    double max_energy_kev; // zero preserves the original dosecurve-v1 cutoff
    int n;
    uint32_t id;
    bool energy;
    char line[256];
} dc_table_t;

// For historical rows, combine this copy with the segment calibration.
// CRC-32/ISO-HDLC of exact input bytes. Reserve zero for no energy curve.
uint32_t spectrogram_curve_id(void);
bool spectrogram_curve_copy(dc_table_t *out,uint32_t *id);

static inline uint32_t dc_crc_byte(uint32_t crc,unsigned char b)
{
    crc^=b;
    for (int bit=0;bit<8;bit++)
        crc=(crc>>1)^((crc&1u)?UINT32_C(0xedb88320):0u);
    return crc;
}

static inline char *dc_trim(char *s)
{
    while (*s==' ' || *s=='\t') ++s;
    size_t n=strlen(s);
    while (n && strchr(" \t\r",s[n-1])) s[--n]=0;
    return s;
}
static inline bool dc_number(char *s,double *value)
{
    if (!*s || strspn(s,"0123456789.eE+-")!=strlen(s)) return false;
    char *end;
    errno=0;
    double x=strtod(s,&end);
    if (errno || *end || !isfinite(x) || x<0 || x>FLT_MAX || (x>0 && x<FLT_MIN)) return false;
    *value=x;
    return true;
}
static inline int dc_split(char *s,char **v)
{
    int n=0;
    for (;;) {
        if (n==3) return 0;
        char *sep=strchr(s,',');
        if (sep) *sep=0;
        v[n++]=dc_trim(s);
        if (!sep) return n;
        s=sep+1;
    }
}

// Reject mixed formats, partial rows and embedded NULs. An energy header
// is mandatory even when the comment declaring dosecurve-v1 is present.
static inline bool dc_parse(FILE *fp,dc_table_t *t,int channels)
{
    int declared=0,cols=0,ix=0,ih=1,ia=2;
    memset(t,0,sizeof *t);
    uint32_t crc=UINT32_MAX;
    for (;;) {
        size_t len=0;
        int c;
        while ((c=fgetc(fp))!=EOF && c!='\n') {
            if (c==0 || len+1>=sizeof t->line) return false;
            crc=dc_crc_byte(crc,(unsigned char)c);
            t->line[len++]=(char)c;
        }
        if (c=='\n') crc=dc_crc_byte(crc,'\n');
        if (!len && c==EOF) break;
        t->line[len]=0;
        char *s=t->line;
        if (!strncmp(s,"\xef\xbb\xbf",3)) s+=3;
        s=dc_trim(s);
        if (!*s) continue;
        if (*s=='#') {
            s=dc_trim(s+1);
            static const char limit[]="max_energy_keV:";
            if (!strncmp(s,limit,sizeof limit-1)) {
                if (cols || t->max_energy_kev ||
                    !dc_number(dc_trim(s+sizeof limit-1),&t->max_energy_kev) ||
                    t->max_energy_kev<25.0 || t->max_energy_kev>DC_EDGE_TOP_KEV) return false;
            } else if (!strncmp(s,"format:",7)) {
                if (cols || declared) return false;
                s=dc_trim(s+7);
                if (!strcmp(s,"dosecurve-v1")) declared=3;
                else if (!strcmp(s,"dosecurve-ch-v0")) declared=2;
                else return false;
            }
            continue;
        }
        char *v[3];
        int n=dc_split(s,v);
        if (n!=2 && n!=3) return false;
        if (!cols) {
            if (declared && declared!=n) return false;
            cols=n;
            if (n==3) {
                ix=ih=ia=-1;
                for (int j=0;j<n;j++) {
                    if (!strcmp(v[j],"E_keV")) ix=j;
                    if (!strcmp(v[j],"G_h10_uSv_h_per_cps")) ih=j;
                    if (!strcmp(v[j],"G_ka_uGy_h_per_cps")) ia=j;
                }
                if (ix<0 || ih<0 || ia<0) return false;
                t->energy=true;
                continue;
            }
            if (!strcmp(v[0],"channel") && (!strcmp(v[1],"k_factor") ||
                !strcmp(v[1],"dose_k") || !strcmp(v[1],"k"))) continue;
        }
        if (n!=cols || t->n>=DC_MAX) return false;
        double x,h,ka;
        if (!dc_number(v[ix],&x) || !dc_number(v[ih],&h)) return false;
        int j=t->n;
        if (t->energy) {
            if (!dc_number(v[ia],&ka) || ka<=0 || h<=0 || x<=0 ||
                (j && x<=t->x[j-1])) return false;
        } else {
            x=(float)x; h=(float)h;
            if (x>=channels) return false;
            while (j>0 && x<t->x[j-1]) {
                t->x[j]=t->x[j-1]; t->h[j]=t->h[j-1]; j--;
            }
            if (j && x==t->x[j-1]) return false;
        }
        t->x[j]=x; t->h[j]=h; t->n++;
    }
    if (ferror(fp) || (t->energy ? t->n<2 || t->x[0]!=25.0 : t->n==0)) return false;
    if (t->max_energy_kev && (declared!=3 || !t->energy ||
        t->max_energy_kev>t->x[t->n-1])) return false;
    if (t->energy) t->id=(~crc==0u) ? 1u : ~crc;
    return true;
}

// Requires exclusive ownership of lut. On failure the entire LUT is invalid.
static inline bool dc_build(const dc_table_t *t,const double *coeff,int order,
                            float *lut,int channels)
{
    int p=0;
    const double top=t->max_energy_kev ? t->max_energy_kev : DC_DEFAULT_TOP_KEV;
    double previous=0;
    bool any=false;
    if (!t->n || (t->energy && (!coeff || order<1 || order>4))) return false;
    for (int ch=0;ch<channels;ch++) {
        double x=ch;
        if (t->energy) {
            x=coeff[order];
            for (int j=order;j>0;j--) x=x*ch+coeff[j-1];
            if (!isfinite(x) || (ch && x<=previous)) return false;
            previous=x;
            if (ch==channels-1 || x<20.0 || x>top || x>DC_EDGE_TOP_KEV || x>t->x[t->n-1]) {
                lut[ch]=0;
                continue;
            }
            any=true;
        }
        if (x<=t->x[0]) {lut[ch]=(float)t->h[0];continue;}
        if (x>=t->x[t->n-1]) {lut[ch]=(float)t->h[t->n-1];continue;}
        while (p+1<t->n-1 && x>=t->x[p+1]) p++;
        if (t->energy) {
            double f=log(x/t->x[p])/log(t->x[p+1]/t->x[p]);
            if (!isfinite(f)) return false;
            lut[ch]=(float)(t->h[p]+f*(t->h[p+1]-t->h[p]));
        } else {
            float f=((float)x-(float)t->x[p])/((float)t->x[p+1]-(float)t->x[p]);
            lut[ch]=(float)t->h[p]+f*((float)t->h[p+1]-(float)t->h[p]);
        }
    }
    return !t->energy || any;
}
