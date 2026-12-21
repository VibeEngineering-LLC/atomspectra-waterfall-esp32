#pragma once
// Included only by sd_archive.c. All state and file operations belong to its
// single FAT worker. No web client or TCP connection is required.
#include "dosecurve_engine.h"
#include "wf_dose_sidecar.h"
#define MD_SUFFIX ".dose.csv"
static void md_path(char *out,const char *base){
    snprintf(out,128,"%s/%.59s" MD_SUFFIX,dir,base);
}
// Only touch sidecars with our identifying header, never arbitrary card files.
static int md_identity(const char *path,uint32_t id){
    FILE *f=fopen(path,"rb");
    if(!f)return errno==ENOENT?0:-1;
    char b[128];uint32_t found=0,hdr=0,bytes=0;uint64_t size=0;
    int end=0;
    bool ok=fgets(b,sizeof b,f) && sscanf(b,"# curve_crc32: %8" SCNx32
        " aswf_header: %8" SCNx32 " aswf_bytes: %16" SCNx64 " csv_bytes: %8" SCNx32 "%n",
        &found,&hdr,&size,&bytes,&end)==4 && end>0 && !strcmp(b+end,"\n");
    fclose(f);
    if(!ok || !found)return -1; // do not overwrite unrelated files
    if(!id || found!=id)return 2;
    struct stat st;
    if(stat(path,&st) || bytes<100 || (uint64_t)st.st_size!=bytes)return 2;
    size_t len=strlen(path);
    if(len>=128 || len<sizeof MD_SUFFIX)return -1;
    char parent[128];strcpy(parent,path);parent[len-(sizeof MD_SUFFIX-1)]=0;
    if(stat(parent,&st) || (uint64_t)st.st_size!=size)return 2;
    f=fopen(parent,"rb");
    if(!f)return -1;
    uint8_t head[32];
    ok=fread(head,1,sizeof head,f)==sizeof head && (!memcmp(head,"ASW7",4) || !memcmp(head,"ASW8",4)) &&
       aswf7_get_u32(head+28)==hdr;
    fclose(f);
    return ok?1:2;
}
static bool md_available(const char *name,uint32_t id){
    if(!id || strlen(name)!=59 || !valid_name(name))return false;
    char path[128];md_path(path,name);
    return md_identity(path,id)==1;
}
static bool md_request(const char *name){
    if(strlen(name)!=59+sizeof(MD_SUFFIX)-1 || strcmp(name+59,MD_SUFFIX))return false;
    char base[60];memcpy(base,name,59);base[59]=0;
    return md_available(base,spectrogram_curve_id());
}
