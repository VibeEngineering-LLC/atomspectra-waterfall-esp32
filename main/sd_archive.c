// All FAT I/O, including eject, runs on one worker. Never write outside our namespace.
#include "sd_archive.h"
#include "atomspectra.h"
#include "spectrogram.h"
#include "boot_config.h"
#include "monitor.h"
#include "debug_log_ring.h"
#include "driver/sdspi_host.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_crc.h"
#include "nvs.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <inttypes.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <math.h>
#include <time.h>
#include <ctype.h>
#include <fcntl.h>
#include "esp_system.h"

extern bool web_csrf_check(httpd_req_t *);
#define ROOT "/sd"
#define RESERVE (2*1024*1024)
#define PAGE 24
#define BLOCK 8192
static sdmmc_card_t *card;
static QueueHandle_t requests;
static char dir[24], live[96], dose[96];
static uint8_t *buf;
static wf_seg_reg_t *registry;
static spectrum_data_t *snap;
static uint64_t capacity, avail, traffic, seconds_left;
static uint32_t copied, faults;
static int64_t start_us;
static bool ring, bus;
static const char *state="offline";
static const char *problem="";
static uint32_t tag,key,cursor;
static char marker[64],owner[9];
static bool finish(FILE *f);
static FILE *create_new(const char *path){
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0600);
    if(fd<0)return NULL;
    FILE *f=fdopen(fd,"wb");
    if(!f)close(fd);
    return f;
}
// One owner record on this card. Never truncate a file from an unverified directory.
static bool open_directory(void){
    snprintf(dir,sizeof dir,ROOT "/WF%08" PRIX32,tag);
    snprintf(owner,sizeof owner,"%08" PRIX32,key);
    snprintf(marker,sizeof marker,"%s/owner.dat",dir);
    uint32_t header[]={0x57465344,tag,key,0,~0U};
    cursor=0;
    if(mkdir(dir,0775)==0){
        FILE *f=create_new(marker);
        if(!f)return false;
        bool ok=fwrite(header,sizeof header,1,f)==1;
        return finish(f)&&ok;
    }
    if(errno!=EEXIST)return false;
    FILE *f=fopen(marker,"rb");
    if(!f)return false;
    uint32_t data[5];
    bool ok=fread(data,sizeof data,1,f)==1 && !memcmp(header,data,12) && fgetc(f)==EOF && !ferror(f);
    fclose(f);
    if(ok && data[3]==~data[4])cursor=data[3];
    return ok;
}
static void fault(const char *msg){ problem=msg; faults++; }

// Copy a few scalar fields only. /api/system must never wait for the card.
typedef struct { const char *state; uint64_t total,free; uint32_t errors,copied; } sd_info_t;
static portMUX_TYPE info_lock=portMUX_INITIALIZER_UNLOCKED;
static sd_info_t info={.state="starting"};
static void publish(void){
    sd_info_t now={state,capacity,avail,faults,copied};
    portENTER_CRITICAL(&info_lock);
    info=now;
    portEXIT_CRITICAL(&info_lock);
}
void sd_summary(cJSON *root){
    portENTER_CRITICAL(&info_lock);
    sd_info_t s=info;
    portEXIT_CRITICAL(&info_lock);
    cJSON_AddStringToObject(root,"sd_state",s.state);
    cJSON_AddNumberToObject(root,"sd_total",s.total);
    cJSON_AddNumberToObject(root,"sd_free",s.free);
    cJSON_AddNumberToObject(root,"sd_errors",s.errors);
    cJSON_AddNumberToObject(root,"sd_copied",s.copied);
}
static bool space(void){
    if(!card || esp_vfs_fat_info(ROOT,&capacity,&avail)!=ESP_OK){
        capacity=avail=0;
        return false;
    }
    return true;
}
static void eject(void){
    if(card){
        if(esp_vfs_fat_sdcard_unmount(ROOT,card)!=ESP_OK){
            state="unmount_error"; fault(state); return;
        }
        card=NULL;
    }
    if(bus && spi_bus_free(SPI2_HOST)==ESP_OK) bus=false;
    ring=false;problem="";state="ejected"; capacity=avail=seconds_left=0;
    live[0]=dose[0]=0;
}
static void mount_sd(void){
    if(card) return;
    problem="";
    sdmmc_host_t host=SDSPI_HOST_DEFAULT();
    host.slot=SPI2_HOST;
    host.max_freq_khz=10000;
    spi_bus_config_t cfg={.mosi_io_num=6,.miso_io_num=5,.sclk_io_num=7,
        .quadwp_io_num=-1,.quadhd_io_num=-1,.max_transfer_sz=4096};
    if(!bus && spi_bus_initialize(host.slot,&cfg,SDSPI_DEFAULT_DMA)!=ESP_OK){
        state="spi_error"; fault(state); return;
    }
    bus=true;
    sdspi_device_config_t slot=SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs=4; slot.host_id=host.slot;
    esp_vfs_fat_mount_config_t opt={.format_if_mount_failed=false,.max_files=5,
        .disk_status_check_enable=true};
    esp_err_t rc=esp_vfs_fat_sdspi_mount(ROOT,&host,&slot,&opt,&card);
    if(rc!=ESP_OK){
        card=NULL; eject(); state="mount_error"; fault(esp_err_to_name(rc)); return;
    }
    if(!space()){eject(); state="io_error"; fault(state);return;}
    nvs_handle_t n;
    bool ok=nvs_open("sd_archive",NVS_READWRITE,&n)==ESP_OK;
    if(ok){
        uint64_t id=0;
        esp_err_t r=nvs_get_u64(n,"identity",&id);
        if(r==ESP_ERR_NVS_NOT_FOUND){
            esp_fill_random(&id,sizeof id);
            ok=nvs_set_u64(n,"identity",id)==ESP_OK && nvs_commit(n)==ESP_OK;
        }else ok=r==ESP_OK;
        tag=id>>32;key=(uint32_t)id;
        if(ok)ok=open_directory();
        nvs_close(n);
    }
    if(!ok){eject();state="directory_error";fault(state);return;}
    state="ready"; start_us=esp_timer_get_time();traffic=seconds_left=0;
    ring=false;
}
static bool decimal(const char *p,int len){
    for(int i=0;i<len;i++)if(p[i]<'0'||p[i]>'9')return false;
    return true;
}
static bool valid_name(const char *s){
    // WF_YYYYMMDD_HHMMSS_S0000000000_XXXXXXXX_<type>
    if(!s||strlen(s)<48||strncmp(s,"WF_",3)||!decimal(s+3,8)||s[11]!='_'||
        !decimal(s+12,6)||strncmp(s+18,"_S",2)||!decimal(s+20,10)||s[30]!='_'||
        strncmp(s+31,owner,8)||s[39]!='_')return false;
    const char *p=s+40;
    if(!strcmp(p,"dose.csv")||!strcmp(p,"health.log"))return true;
    if(strlen(p)==19&&!strncmp(p,"seg_",4)&&decimal(p+4,10)&&!strcmp(p+14,".aswf"))return true;
    if(strlen(p)!=21||strncmp(p,"spectrum_",9)||strcmp(p+17,".csv"))return false;
    return strspn(p+9,"0123456789ABCDEF")==8;
}
static void path_of(char *out,const char *name){
    snprintf(out,128,"%s/%.90s",dir,name);
}
static bool active(const char *name){
    return !strcasecmp(name,live)||!strcasecmp(name,dose);
}
static bool remove_archive(const char *name){
    if(!valid_name(name)||active(name))return false;
    char p[128];path_of(p,name);
    struct stat st;
    return !stat(p,&st)&&S_ISREG(st.st_mode)&&unlink(p)==0;
}
static bool room(uint64_t needed){
    if(!space()){fault("io_error");return false;}
    while(avail<RESERVE+needed){
        if(!ring){fault("full");return false;}
        DIR *d=opendir(dir);
        if(!d){fault("directory_error");return false;}
        char oldest[96]={0};
        struct dirent *e;
        while((e=readdir(d))){
            if(!valid_name(e->d_name)||active(e->d_name)) continue;
            if(!*oldest||strcmp(e->d_name,oldest)<0) strcpy(oldest,e->d_name);
        }
        closedir(d);
        if(!*oldest||!remove_archive(oldest)||!space()){fault("full");return false;}
    }
    return true;
}
static void stamp(char *out,int64_t t){
    time_t now=t;
    struct tm utc;
    if(t>1600000000 && gmtime_r(&now,&utc)) strftime(out,20,"%Y%m%d_%H%M%S",&utc);
    else strcpy(out,"00000000_000000");
}
static bool finish(FILE *f){
    bool ok=!ferror(f) && fflush(f)==0 && fsync(fileno(f))==0;
    return fclose(f)==0 && ok;
}
static bool copy_segment(wf_seg_reg_t *r,const char *dst){
    if(!room(r->bytes)||!spectrogram_seg_pin_read(r->idx)) return false;
    char src[80],tmp[144];
    snprintf(src,sizeof src,"/storage/wf/seg_%05" PRIu32 ".aswf",r->idx);
    snprintf(tmp,sizeof tmp,"%s.%08" PRIX32 ".part",dst,esp_random());
    FILE *in=fopen(src,"rb"), *out=in?create_new(tmp):NULL;
    uint32_t bytes=0,crc=0,check=0;
    bool ok=false;
    if(out){
        size_t n;
        while((n=fread(buf,1,BLOCK,in))!=0){
            if(fwrite(buf,1,n,out)!=n) break;
            bytes+=n; crc=esp_crc32_le(crc,buf,n);
            vTaskDelay(1);
        }
        ok=finish(out) && feof(in) && !ferror(in) && bytes==r->bytes;
    }
    if(in) fclose(in);
    spectrogram_seg_unpin_read(r->idx);
    if(ok){
        FILE *v=fopen(tmp,"rb");
        ok=false;
        if(v){
            size_t n,total=0;
            while((n=fread(buf,1,BLOCK,v))!=0){
                total+=n;check=esp_crc32_le(check,buf,n);vTaskDelay(1);
            }
            ok=feof(v)&&!ferror(v)&&total==bytes&&check==crc;
            fclose(v);
        }
    }
    if(!ok||rename(tmp,dst)){
        if(out)unlink(tmp);
        fault("segment_error");return false;
    }
    traffic+=bytes;copied++;
    return true;
}


// Segment numbers are monotonic (wf_seg_seq_resume). A per-card high-water
// mark avoids reimporting intentionally deleted or rotated files on restart.
static bool same_segment(uint32_t idx,const char *dst,uint32_t expected){
    if(!spectrogram_seg_pin_read(idx))return false;
    char src[80];
    snprintf(src,sizeof src,"/storage/wf/seg_%05" PRIu32 ".aswf",idx);
    FILE *a=fopen(src,"rb"),*b=fopen(dst,"rb");
    size_t n,total=0;
    bool ok=false;
    if(a&&b){
        while((n=fread(buf,1,BLOCK/2,a))!=0){
            if(fread(buf+BLOCK/2,1,n,b)!=n||memcmp(buf,buf+BLOCK/2,n))break;
            total+=n;vTaskDelay(1);
        }
        ok=total==expected&&feof(a)&&!ferror(a)&&!ferror(b);
    }
    if(a)fclose(a);
    if(b)fclose(b);
    spectrogram_seg_unpin_read(idx);
    return ok;
}
static void sync_segments(void){
    int n=spectrogram_seg_registry_snapshot(registry,WF_SEG_REG_MAX);
    for(int i=0;i<n;i++){
        wf_seg_reg_t *r=&registry[i];
        if(r->idx<=cursor||!r->finalized||!r->valid||r->fin_err||!r->bytes) continue;
        char date[20],name[96],dst[128];
        stamp(date,r->t_first?r->t_first:r->started_at);
        snprintf(name,sizeof name,"WF_%s_S%010" PRIu32 "_%s_seg_%010" PRIu32 ".aswf",date,r->session,owner,r->idx);
        path_of(dst,name);
        struct stat st;
        if(stat(dst,&st)){
            if(errno!=ENOENT||!copy_segment(r,dst)) return;
        }else if(!S_ISREG(st.st_mode)||st.st_size!=r->bytes||!same_segment(r->idx,dst,r->bytes)){fault("segment_mismatch");return;}
        uint32_t pair[]={r->idx,~r->idx};
        FILE *f=fopen(marker,"r+b");
        if(!f){fault("cursor_error");return;}
        bool written=fseek(f,12,SEEK_SET)==0 && fwrite(pair,sizeof pair,1,f)==1;
        if(!finish(f)||!written){fault("cursor_error");return;}
        cursor=r->idx;
        break; // service web requests between large transfers
    }
}
static bool append_line(const char *name,const char *header,const char *line){
    char p[128];path_of(p,name);
    struct stat st;
    bool fresh=stat(p,&st)!=0;
    FILE *f=fopen(p,"a");
    if(!f) return false;
    bool ok=(!fresh||fputs(header,f)>=0)&&fputs(line,f)>=0;
    if(!finish(f)||!ok) return false;
    traffic+=strlen(line);
    return true;
}
static bool telemetry(void){
    if(!room(8192))return false;
    time_t t=time(NULL);
    char date[20],line[240];stamp(date,t);
    uint32_t session=boot_config_get_session();
    snprintf(live,sizeof live,"WF_%.8s_000000_S%010" PRIu32 "_%s_health.log",date,session,owner);
    snprintf(dose,sizeof dose,"WF_%.8s_000000_S%010" PRIu32 "_%s_dose.csv",date,session,owner);
    int64_t up=esp_timer_get_time()/1000000;
    bool usb=usb_host_cdc_is_connected();
    snprintf(line,sizeof line,"%lld,%lld,%d,%d,%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 "\n",
        (long long)t,(long long)up,usb,wifi_is_connected(),esp_get_free_heap_size(),
        debug_log_ring_dropped(),copied,faults);
    if(!append_line(live,"unix,uptime_s,usb,wifi,heap,log_dropped,archived,errors\n",line))return false;
    if(usb){
        spec_dose_t dz={0};monitor_dose_live(10,&dz);
        if(dz.have&&isfinite(dz.rate)){
            snprintf(line,sizeof line,"%lld,%lld,%.9g,%" PRIu32 ",%s\n",(long long)t,(long long)up,
                     (double)dz.rate,dz.w,dz.mode);
            if(!append_line(dose,"unix,uptime_s,uSv_per_h,window_s,mode\n",line))return false;
        }
    }
    return true;
}
static bool snapshot(void){
    if(!spectrum_get_snapshot(snap)||!snap->valid) return false;
    if(!room(196608))return false;
    char date[20],name[96],p[128],tmp[144];
    stamp(date,time(NULL));
    snprintf(name,sizeof name,"WF_%s_S%010" PRIu32 "_%s_spectrum_%08" PRIX32 ".csv",
             date,boot_config_get_session(),owner,esp_random());
    path_of(p,name);
    snprintf(tmp,sizeof tmp,"%s.part",p);
    FILE *f=create_new(tmp);
    if(!f)return false;
    setvbuf(f,(char *)buf,_IOFBF,BLOCK);
    fprintf(f,"# seconds,%" PRIu32 ",counts,%" PRIu32 "\n",snap->total_time_sec,snap->total_counts);
    if(snap->calib_valid){
        fprintf(f,"# calibration");
        for(int j=0;j<CALIB_COEFFS;j++)fprintf(f,",%.17g",snap->calibration[j]);
        fputc('\n',f);
    }
    fputs("channel,counts\n",f);
    for(int i=0;i<SPECTRUM_CHANNELS;i++)fprintf(f,"%d,%" PRIu32 "\n",i,snap->bins[i]);
    long bytes=ftell(f);
    if(!finish(f)||bytes<=0||rename(tmp,p)){unlink(tmp);return false;}
    traffic+=bytes;return true;
}
static bool probe(void){
    char p[128];
    snprintf(p,sizeof p,"%s/test%08" PRIx32 ".tmp",dir,esp_random());
    int fd=open(p,O_WRONLY|O_CREAT|O_EXCL,0600);
    if(fd<0)return false;
    esp_fill_random(buf,BLOCK/2);
    bool ok=write(fd,buf,BLOCK/2)==BLOCK/2 && fsync(fd)==0;
    if(close(fd))ok=false;
    FILE *f=fopen(p,"rb");
    ok=ok&&f&&fread(buf+BLOCK/2,1,BLOCK/2,f)==BLOCK/2&&!memcmp(buf,buf+BLOCK/2,BLOCK/2);
    if(f) fclose(f);
    return unlink(p)==0 && ok;
}
static esp_err_t send_file(httpd_req_t *req,const char *name){
    char path[128];path_of(path,name);
    FILE *f=fopen(path,"rb");
    if(!f)return httpd_resp_send_err(req,HTTPD_404_NOT_FOUND,"not found");
    httpd_resp_set_type(req,strstr(name,".aswf")?"application/octet-stream":"text/plain; charset=utf-8");
    esp_err_t rc=ESP_OK;
    size_t n;
    while((n=fread(buf,1,BLOCK,f))!=0){
        rc=httpd_resp_send_chunk(req,(char*)buf,n);
        if(rc!=ESP_OK)break;
    }
    if(ferror(f))rc=ESP_FAIL;
    fclose(f);
    if(rc!=ESP_OK){httpd_sess_trigger_close(req->handle,httpd_req_to_sockfd(req));return rc;}
    return httpd_resp_send_chunk(req,NULL,0);
}
static void listing(cJSON *obj,int offset,bool segments){
    DIR *d=opendir(dir);
    if(!d){fault("directory_error");return;}
    if(!strcmp(problem,"directory_error"))problem="";
    cJSON *items=cJSON_AddArrayToObject(obj,"files");
    int seen=0,used=0;
    struct dirent *e;
    while((e=readdir(d))){
        if(!valid_name(e->d_name)||(segments&&!strstr(e->d_name,".aswf"))||seen++<offset)continue;
        if(used>=PAGE){cJSON_AddNumberToObject(obj,"next",offset+used);break;}
        char p[128];path_of(p,e->d_name);
        struct stat st;
        if(stat(p,&st)||!S_ISREG(st.st_mode))continue;
        cJSON *it=cJSON_CreateObject();
        if(!it)break;
        cJSON_AddStringToObject(it,"name",e->d_name);
        cJSON_AddNumberToObject(it,"bytes",st.st_size);
        cJSON_AddBoolToObject(it,"active",active(e->d_name));
        cJSON_AddItemToArray(items,it);
        used++;
    }
    closedir(d);
}


static esp_err_t handle(httpd_req_t *req){
    char query[180]={0},name[96]={0},action[24]={0},page[12]={0};
    bool post=req->method==HTTP_POST;
    if(httpd_req_get_url_query_len(req)>0 && httpd_req_get_url_query_str(req,query,sizeof query)!=ESP_OK)
        return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"query");
    if(httpd_query_key_value(query,"name",name,sizeof name)!=ESP_OK)name[0]=0;
    httpd_query_key_value(query,"action",action,sizeof action);
    httpd_query_key_value(query,"offset",page,sizeof page);
    bool ok=true;
    if(post && !strcmp(action,"mount")){
        if(!card){cursor=0;mount_sd();}
        ok=card!=NULL;
    }else if(post && !strcmp(action,"eject")){
        eject();ok=!card;
    }else if(card && !strcmp(state,"ready")){
        if(post){
            if(!strcmp(action,"ring-on"))ring=true;
            else if(!strcmp(action,"ring-off"))ring=false;
            else if(!strcmp(action,"test"))ok=probe();
            else if(!strcmp(action,"snapshot"))ok=snapshot();
            else if(!strcmp(action,"delete")&&valid_name(name)&&!active(name)){
                ok=remove_archive(name);
            }else ok=false;
        }else if(*name){
            if(!valid_name(name))return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"name");
            return send_file(req,name);
        }
    }else if(post||*name)ok=false;
    cJSON *o=cJSON_CreateObject();
    if(!o)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");
    if(card&&!strcmp(state,"ready")){
        if(!space()){eject();state="io_error";fault(state);ok=false;}
        else if(!post)listing(o,atoi(page),!strcmp(action,"segments"));
    }
    publish();
    cJSON_AddBoolToObject(o,"ok",ok);
    cJSON_AddStringToObject(o,"state",state);
    cJSON_AddStringToObject(o,"warning",problem);
    cJSON_AddNumberToObject(o,"total",capacity);
    cJSON_AddNumberToObject(o,"free",avail);
    cJSON_AddNumberToObject(o,"errors",faults);
    cJSON_AddNumberToObject(o,"copied",copied);
    cJSON_AddNumberToObject(o,"last_segment",cursor);
    cJSON_AddBoolToObject(o,"ring",ring);
    if(seconds_left)cJSON_AddNumberToObject(o,"remaining_s",seconds_left);
    char *json=cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if(!json)return httpd_resp_send_err(req,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");
    httpd_resp_set_type(req,"application/json");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    esp_err_t rc=httpd_resp_sendstr(req,json);
    cJSON_free(json);return rc;
}
static void worker(void *arg){
    int64_t next_log=0,next_snap=0,next_sync=0;
    mount_sd();
    for(;;){
        int64_t now=esp_timer_get_time()/1000000;
        if(card&&!strcmp(state,"ready")){
            if(now>=next_log){
                if(!telemetry() && !*problem)fault("log_error");
                next_log=now+60;
            }
            if(now>=next_snap && usb_host_cdc_is_connected()){
                next_snap=now+(snapshot()?3600:60);
            }
            if(now>=next_sync){
                sync_segments();next_sync=now+5;
                int64_t elapsed=now-start_us/1000000;
                if(elapsed>=60 && copied && traffic && avail>RESERVE)
                    seconds_left=(uint64_t)((avail-RESERVE)*((double)elapsed/traffic));
                else seconds_left=0;
            }
        }
        publish();
        httpd_req_t *req;
        if(xQueueReceive(requests,&req,pdMS_TO_TICKS(1000))){
            handle(req);
            httpd_req_async_handler_complete(req);
        }
    }
}
esp_err_t sd_request(httpd_req_t *req){
    if(req->method==HTTP_POST && !web_csrf_check(req))return ESP_FAIL;
    httpd_req_t *cp=NULL;
    if(!requests || !uxQueueSpacesAvailable(requests) || httpd_req_async_handler_begin(req,&cp)!=ESP_OK){
        httpd_resp_set_status(req,"503 Service Unavailable");
        return httpd_resp_sendstr(req,"SD busy");
    }
    if(!xQueueSend(requests,&cp,0)){
        httpd_resp_send_err(cp,HTTPD_500_INTERNAL_SERVER_ERROR,"busy");
        httpd_req_async_handler_complete(cp);
    }
    return ESP_OK;
}
void sd_archive_init(void){
    buf=heap_caps_malloc(BLOCK,MALLOC_CAP_SPIRAM);
    snap=heap_caps_malloc(sizeof(*snap),MALLOC_CAP_SPIRAM);
    registry=heap_caps_malloc(WF_SEG_REG_MAX*sizeof(*registry),MALLOC_CAP_SPIRAM);
    if(!buf||!snap||!registry){state="memory_error";publish();return;}
    requests=xQueueCreate(3,sizeof(httpd_req_t *));
    if(requests && xTaskCreate(worker,"sd_archive",10240,NULL,3,NULL)!=pdPASS){
        vQueueDelete(requests);requests=NULL;
    }
    if(!requests){state="memory_error";publish();}
}

