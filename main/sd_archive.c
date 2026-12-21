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
#include <stdlib.h>
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_netif.h"
#include "lwip/sockets.h"

extern bool web_csrf_check(httpd_req_t *);
#define ROOT "/sd"
#define RESERVE (2*1024*1024)
#define PAGE 24
#define BLOCK 8192
static sdmmc_card_t *card;
// At most four HTTP jobs (previously one executing and three waiting).
// A stream owns at most two queued/in-flight blocks. Its replies and ACKs
// use independent credits, so neither queue can fill from control traffic.
#define SD_JOBS 4
#define SD_SLOTS 2
static QueueHandle_t requests, replies;
static unsigned admitted; // info_lock
typedef struct {
    httpd_req_t *req;
    bool ram, ack, failed, last;
    unsigned slot;
    size_t bytes;
    int64_t send_us, end_us;
    bool attempted;
} sd_job_t;
typedef enum { TX_ERROR, TX_JSON, TX_BUSY, TX_BLOCK } tx_kind_t;
typedef struct {
    httpd_req_t *req;
    tx_kind_t kind;
    const char *text;
    httpd_err_code_t error;
    unsigned slot;
    size_t size;
    bool last, abort;
} tx_msg_t;
static uint8_t *payload[SD_SLOTS];
// Accessed only by the FAT owner. HTTP owns each payload until its ACK.
static struct {
    httpd_req_t *req;
    int fd;
    char name[96], path[128];
    bool busy, ram, small, failed, final_queued, reopen, occupied[SD_SLOTS];
    unsigned iface;
    uint8_t *dma;
    size_t offset, length;
} stream={.fd=-1};
static void cancel_read(void){
    if(stream.fd>=0){close(stream.fd);stream.fd=-1;}
    if(stream.dma){heap_caps_free(stream.dma);stream.dma=NULL;}
}
static void abort_read(void){
    if(stream.busy && !stream.ram && !stream.final_queued){
        stream.failed=true;
        cancel_read();
    }
}
static bool protected_file(const char *name){
    return stream.name[0] && !strcasecmp(name,stream.name);
}
static bool ram_pending; // protected by info_lock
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
static void ov_reset(void);

static void eject(void){
    abort_read();

    ov_reset();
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
static void mount_sd(int khz){
    if(card) return;
    problem="";
    sdmmc_host_t host=SDSPI_HOST_DEFAULT();
    host.slot=SPI2_HOST;
    host.max_freq_khz=khz;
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
        card=NULL; eject();
        if(khz>10000){mount_sd(10000);return;}
        state="mount_error"; fault(esp_err_to_name(rc)); return;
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
static char overview_source[96];
static bool active(const char *name){
    return !strcasecmp(name,live)||!strcasecmp(name,dose)||!strcasecmp(name,overview_source);
}
#include "sd_dose.h"
static bool remove_archive(const char *name){
    if(!valid_name(name)||active(name)||protected_file(name))return false;
    char p[128];path_of(p,name);
    struct stat st;
    if(stat(p,&st)||!S_ISREG(st.st_mode)||unlink(p))return false;
    if(strstr(name,".aswf")){
        char csv[128];md_path(csv,name);
        if(md_identity(csv,0)==2 && unlink(csv))fault("dose_cleanup");
        char derived[144];
        snprintf(derived,sizeof derived,"%s.wfo",p);
        FILE *preview=fopen(derived,"rb");
        if(preview){
            uint32_t signature;
            bool ours=fread(&signature,4,1,preview)==1 && signature==0x384f4657;
            fclose(preview);
            if(ours)unlink(derived);
        }
    }
    return true;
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
            if(!valid_name(e->d_name)||active(e->d_name)||protected_file(e->d_name)) continue;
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
// SD worker only. Since boot, including previews and interrupted transfers.
static uint64_t dl_read_us,dl_send_us,dl_bytes,dl_files;
static uint64_t dl_blocks,dl_fallback;
// SD worker only. Minima cover pre-allocation samples, not the whole heap lifetime.
static size_t dl_dma_free,dl_dma_largest,dl_dma_min_free,dl_dma_min_largest;
static uint64_t dl_dma_low_free,dl_dma_small_block,dl_dma_alloc_fail;
static int64_t dl_max_read,dl_max_send;
typedef struct {
    uint64_t files,bytes,read_us,send_us,slow100,slow500;
} transfer_t;
enum {DL_OTHER,DL_LAN,DL_STA,DL_RAM};
static const char *const labels[]={"other","lan","wifi","ram"};
static transfer_t transfers[4];
static unsigned ram_iface;

// Classify by the accepted local IPv4 endpoint, not the default route.
static bool local_match(const char *key,uint32_t addr){
    esp_netif_t *net=esp_netif_get_handle_from_ifkey(key);
    esp_netif_ip_info_t ip;
    return net && esp_netif_is_netif_up(net) && esp_netif_get_ip_info(net,&ip)==ESP_OK &&
           ip.ip.addr==addr;
}
static unsigned local_iface(httpd_req_t *req){
    union {struct sockaddr sa;struct sockaddr_in v4;struct sockaddr_in6 v6;} local={0};
    socklen_t len=sizeof local;
    if(getsockname(httpd_req_to_sockfd(req),&local.sa,&len))return DL_OTHER;
    uint32_t addr;
    if(local.sa.sa_family==AF_INET)addr=local.v4.sin_addr.s_addr;
    else if(local.sa.sa_family==AF_INET6){
        static const uint8_t mapped[12]={0,0,0,0,0,0,0,0,0,0,255,255};
        const uint8_t *ip=(const uint8_t *)&local.v6.sin6_addr;
        if(memcmp(ip,mapped,sizeof mapped))return DL_OTHER;
        memcpy(&addr,ip+12,sizeof addr);
    }else return DL_OTHER;
    if(!addr)return DL_OTHER;
    bool lan=local_match("ETH_DEF",addr),sta=local_match("WIFI_STA_DEF",addr);
    return lan==sta?DL_OTHER:(lan?DL_LAN:DL_STA);
}
// HTTP never touches a FAT descriptor, the shared SD buffer or SD counters.
// Each admitted control job produces one reply. The sole file/RAM stream
// produces one message per occupied slot. Queue capacity is SD_JOBS+SD_SLOTS.
static esp_err_t enqueue_reply(tx_msg_t msg){
    xQueueSend(replies,&msg,portMAX_DELAY); // capacity reserved at admission
    return ESP_OK;
}
static esp_err_t reply_error(httpd_req_t *req,httpd_err_code_t code,const char *text){
    return enqueue_reply((tx_msg_t){.req=req,.kind=TX_ERROR,.error=code,.text=text});
}
static esp_err_t reply_json(httpd_req_t *req,char *json){
    if(!json)return reply_error(req,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");
    return enqueue_reply((tx_msg_t){.req=req,.kind=TX_JSON,.text=json});
}
static void sender(void *arg){
    (void)arg;
    bool broken=false; // only one stream, control replies can interleave
    tx_msg_t m;
    for(;;){
        if(xQueueReceive(replies,&m,portMAX_DELAY)!=pdTRUE)continue;
        sd_job_t ack={.ack=true,.last=m.last,.slot=m.slot};
        bool block=m.kind==TX_BLOCK;
        esp_err_t rc=ESP_OK;
        if(!block){
            if(m.kind==TX_JSON){
                rc=httpd_resp_sendstr(m.req,m.text);
                cJSON_free((void *)m.text);
            }else if(m.kind==TX_BUSY){
                httpd_resp_set_status(m.req,"503 Service Unavailable");
                rc=httpd_resp_sendstr(m.req,"SD busy");
            }else rc=httpd_resp_send_err(m.req,m.error,m.text);
        }else{
            if(m.abort)broken=true;
            if(!broken && m.size){
                int64_t start=esp_timer_get_time();
                rc=httpd_resp_send_chunk(m.req,(const char *)payload[m.slot],m.size);
                ack.send_us=esp_timer_get_time()-start;
                ack.attempted=true;
                if(rc==ESP_OK)ack.bytes=m.size;
                else broken=true;
            }
            if(!broken && m.last){
                int64_t start=esp_timer_get_time();
                rc=httpd_resp_send_chunk(m.req,NULL,0);
                ack.end_us=esp_timer_get_time()-start;
                if(rc!=ESP_OK)broken=true;
            }
            ack.failed=broken;
        }
        if(!block || m.last){
            if((block && broken) || rc!=ESP_OK)
                httpd_sess_trigger_close(m.req->handle,httpd_req_to_sockfd(m.req));
            httpd_req_async_handler_complete(m.req);
            if(block)broken=false;
        }
        if(block){
            xQueueSend(requests,&ack,portMAX_DELAY); // slot reserved until ACK
        }else{
            portENTER_CRITICAL(&info_lock);
            admitted--;
            portEXIT_CRITICAL(&info_lock);
        }
    }
}

static esp_err_t netstats(httpd_req_t *req){
    // Four objects with six uint64 fields each fit in 1 KiB, even at UINT64_MAX.
    char body[1024];
    int used=snprintf(body,sizeof body,"{\"ok\":true,\"ram_iface\":\"%s\"",labels[ram_iface]);
    for(unsigned i=0;i<4;i++){
        transfer_t *s=&transfers[i];
        if(used<0 || (size_t)used>=sizeof body)return reply_error(req,HTTPD_500_INTERNAL_SERVER_ERROR,"statistics");
        int n=snprintf(body+used,sizeof body-used,
            ",\"%s\":{\"files\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"read_us\":%" PRIu64
            ",\"send_us\":%" PRIu64 ",\"slow100\":%" PRIu64 ",\"slow500\":%" PRIu64 "}",
            labels[i],s->files,s->bytes,s->read_us,s->send_us,s->slow100,s->slow500);
        if(n<0 || (size_t)n>=sizeof body-used)return reply_error(req,HTTPD_500_INTERNAL_SERVER_ERROR,"statistics");
        used+=n;
    }
    body[used++]='}';
    httpd_resp_set_type(req,"application/json");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    char *copy=cJSON_malloc((size_t)used+1);
    if(copy){memcpy(copy,body,used);copy[used]=0;}
    return reply_json(req,copy);
}
static void account_send(transfer_t *s,int64_t elapsed,size_t bytes,bool data){
    s->send_us+=elapsed;
    if(elapsed>=100000)s->slow100++;
    if(elapsed>=500000)s->slow500++;
    s->bytes+=bytes;
    if(s!=&transfers[DL_RAM]){
        dl_send_us+=elapsed;
        if(data && elapsed>dl_max_send)dl_max_send=elapsed;
        dl_bytes+=bytes;
    }
}
static void returned(const sd_job_t *job){
    transfer_t *s=&transfers[stream.iface];
    stream.occupied[job->slot]=false;
    if(job->attempted)account_send(s,job->send_us,job->bytes,true);
    if(job->failed)stream.failed=true;
    if(job->last){
        if(job->end_us || !job->failed)account_send(s,job->end_us,0,false);
        if(!stream.failed){
            s->files++;
            if(!stream.ram)dl_files++;
        }
        portENTER_CRITICAL(&info_lock);
        if(stream.ram)ram_pending=false;
        admitted--;
        portEXIT_CRITICAL(&info_lock);
        memset(&stream,0,sizeof stream);
        stream.fd=-1;
    }
}
// One bounded slot at a time. No blocking wait for a sender or a free slot.
// A successful response has exactly the initial stat length, even for logs.
static bool fill_slot(unsigned slot){
    uint8_t *out=payload[slot];
    size_t target=stream.length-stream.offset;
    size_t limit=stream.small?4096:BLOCK;
    if(target>limit)target=limit;
    if(stream.ram){
        memset(out,0,target);
    }else{
        if(stream.fd<0){
            stream.fd=open(stream.path,O_RDONLY);
            if(stream.fd<0 || lseek(stream.fd,(off_t)stream.offset,SEEK_SET)!=(off_t)stream.offset)return false;
        }
        for(size_t pos=0;pos<target;){
            size_t take=target-pos;
            if(take>4096)take=4096;
            int64_t t=esp_timer_get_time();
            ssize_t n=read(stream.fd,stream.dma?stream.dma:out+pos,take);
            int64_t elapsed=esp_timer_get_time()-t;
            dl_read_us+=elapsed;
            transfers[stream.iface].read_us+=elapsed;
            if(elapsed>dl_max_read)dl_max_read=elapsed;
            if(n<=0 || (size_t)n!=take)return false;
            dl_blocks++;
            if(stream.dma)memcpy(out+pos,stream.dma,take);
            pos+=take;
        }
        // Do not retain an open FAT reader across append_line on a live log.
        if(stream.reopen || target==stream.length-stream.offset){
            int fd=stream.fd;stream.fd=-1;
            if(close(fd))return false;
        }
    }
    stream.offset+=target;
    return true;
}
static void pump_stream(void){
    for(unsigned slot=0;slot<SD_SLOTS && stream.busy && !stream.final_queued;slot++){
        if(stream.occupied[slot])continue;
        size_t start=stream.offset;
        if(!stream.failed && !fill_slot(slot))stream.failed=true;
        bool last=stream.failed || stream.offset==stream.length;
        if(last){
            cancel_read();
            stream.final_queued=true;
        }
        stream.occupied[slot]=true;
        enqueue_reply((tx_msg_t){.kind=TX_BLOCK,.req=stream.req,.slot=slot,
                      .size=stream.offset-start,.last=last,.abort=stream.failed});
    }
}
static esp_err_t ramtest(httpd_req_t *req){
    if(stream.busy){
        portENTER_CRITICAL(&info_lock);
        ram_pending=false;
        portEXIT_CRITICAL(&info_lock);
        return enqueue_reply((tx_msg_t){.req=req,.kind=TX_BUSY});
    }
    ram_iface=local_iface(req);
    httpd_resp_set_type(req,"application/octet-stream");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    stream.busy=true;
    stream.req=req;
    stream.ram=true;
    stream.iface=DL_RAM;
    stream.length=1024*1024;
    return ESP_OK;
}
static esp_err_t send_file(httpd_req_t *req,const char *name){
    if(stream.busy)return enqueue_reply((tx_msg_t){.req=req,.kind=TX_BUSY});
    path_of(stream.path,name);
    struct stat st;
    if(stat(stream.path,&st) || !S_ISREG(st.st_mode) || st.st_size<0 ||
       (uint64_t)st.st_size>SIZE_MAX || (stream.fd=open(stream.path,O_RDONLY))<0)
        return reply_error(req,HTTPD_404_NOT_FOUND,"not found");
    stream.busy=true;
    stream.req=req;
    stream.length=(size_t)st.st_size;
    stream.iface=local_iface(req);
    stream.reopen=strstr(name,"_health.log") || strstr(name,"_dose.csv");
    strcpy(stream.name,name);
    char *suffix=strstr(stream.name,".wfo");
    if(!suffix)suffix=strstr(stream.name,MD_SUFFIX);
    if(suffix)*suffix=0; // protect the parent from delete/rotation as well
    // Only the download uses internal memory. Leave the shared archive buffer
    // in PSRAM and reserve internal heap for USB, networking and recording.
    const uint32_t caps=MALLOC_CAP_DMA|MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT;
    const size_t chunk=4096;
    uint8_t *dma=NULL;
    dl_dma_free=heap_caps_get_free_size(caps);
    dl_dma_largest=heap_caps_get_largest_free_block(caps);
    static bool sampled;
    if(!sampled || dl_dma_free<dl_dma_min_free)dl_dma_min_free=dl_dma_free;
    if(!sampled || dl_dma_largest<dl_dma_min_largest)dl_dma_min_largest=dl_dma_largest;
    sampled=true;
    if(dl_dma_free<chunk+12288)dl_dma_low_free++;
    else if(dl_dma_largest<chunk)dl_dma_small_block++;
    else{
        dma=heap_caps_malloc(chunk,caps);
        if(!dma)dl_dma_alloc_fail++;
    }
    if(!dma)dl_fallback++;
    // Keep SD reads at 4 KiB. Restore sd10's 8 KiB HTTP payloads.
    // tx=4 replays the original sd11 transfer for controlled comparisons.
    char query[180],tx[8];
    const bool small=httpd_req_get_url_query_str(req,query,sizeof query)==ESP_OK &&
        httpd_query_key_value(query,"tx",tx,sizeof tx)==ESP_OK && !strcmp(tx,"4");
    stream.dma=dma;
    stream.small=small;
    httpd_resp_set_type(req,strstr(name,MD_SUFFIX)?"text/csv; charset=utf-8":strstr(name,".aswf")?"application/octet-stream":"text/plain; charset=utf-8");
    return ESP_OK;
}
/* Exclusively owned by the SD worker. The archive and its high water mark
 * always take precedence. The derived file cannot evict an ASWF file. */
#include "wf_overview.h"
static struct {
    wfo_t *work;
    FILE *in,*out;
    char dst[144],tmp[160];
    uint32_t next,built,failed,hits,miss;
    bool refresh;
    int64_t scan;
} ov;

static void ov_close(int rc){
    if(ov.in)fclose(ov.in);
    if(ov.out){
        bool ok=finish(ov.out);
        if(rc==1 && ok && (!ov.refresh || unlink(ov.dst)==0) && rename(ov.tmp,ov.dst)==0){
            ov.built++;
            traffic+=ov.work->bytes+4;
        }else{
            unlink(ov.tmp);
            if(rc==1)rc=-1;
        }
    }
    if(rc<0)ov.failed++;
    ov.in=ov.out=NULL;
    overview_source[0]=0;
}
static void ov_reset(void){
    ov_close(0);
    free(ov.work);
    memset(&ov,0,sizeof ov);
}

static bool ov_eligible(const wf_seg_reg_t *r){
    return r->idx<=cursor && r->valid && (r->format==7 || r->format==8) && r->rid_ok && r->rows &&
        r->finalized && r->clean==1 && !r->fin_err && r->step && r->t_first>=r->step;
}
static void ov_path(const wf_seg_reg_t *r,char *name){
    char date[20];
    stamp(date,r->t_first);
    snprintf(name,96,"WF_%s_S%010" PRIu32 "_%s_seg_%010" PRIu32 ".aswf",date,r->session,owner,r->idx);
}
static void ov_tick(int64_t now){
    if(!ov.out){
        if(now<ov.scan)return;
        int n=spectrogram_seg_registry_snapshot(registry,WF_SEG_REG_MAX);
        uint32_t origin=0,last=0,step=0,session=0;
        for(int i=0;i<n;i++){
            wf_seg_reg_t *r=registry+i;
            if(!r->rows)continue;
            /* Same group boundaries as wfrGroup in waterfall.html. */
            int64_t gap=(int64_t)r->t_first-last;
            if(!step || r->step!=step || gap<-(int64_t)step ||
               (session!=r->session && gap>2LL*step+120)){
                origin=r->t_first>=r->step?r->t_first-r->step:0;
                step=r->step;
                last=0;
            }
            if(last<r->t_last)last=r->t_last;
            session=r->session;
            if(!ov_eligible(r)||r->idx<=ov.next)continue;
            ov.next=r->idx;
            char name[96],path[128];
            ov_path(r,name);path_of(path,name);
            snprintf(ov.dst,sizeof ov.dst,"%s.wfo",path);
            struct stat st;
            ov.refresh=false;
            if(!stat(ov.dst,&st)){
                // Flash eviction changes the visible origin, not the archived
                // recording. Keep the existing phase; the viewer checks it.
                uint32_t hdr[8];
                FILE *old=fopen(ov.dst,"rb");
                if(!old)return;
                bool ours=fread(hdr,sizeof hdr,1,old)==1 && hdr[0]==0x384f4657 &&
                    !memcmp(hdr+4,r->record_id,16);
                fclose(old);
                if(!ours || r->step>604800/12 ||
                   (hdr[1]==r->step && hdr[3]==r->rows))
                    return;
                ov.refresh=true;
            }else if(errno!=ENOENT)return;
            if(stat(path,&st)||st.st_size!=r->bytes)return;
            if(!space() || avail<RESERVE+16*1024*1024){ov.scan=now+300;return;}
            if(!ov.work)ov.work=heap_caps_malloc(sizeof(wfo_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
            if(!ov.work){ov.scan=now+60;return;}
            snprintf(ov.tmp,sizeof ov.tmp,"%s.%08" PRIX32 ".part",ov.dst,esp_random());
            strcpy(overview_source,name);
            ov.in=fopen(path,"rb");
            if(ov.in)ov.out=create_new(ov.tmp);
            if(!ov.out||!wfo_start(ov.work,ov.in,ov.out,r->record_id,r->step,origin,r->rows,r->bytes)){
                ov_close(-1);return;
            }
            break;
        }
        if(!ov.out){ov.next=0;ov.scan=now+60;return;}
    }
    int rc=wfo_pump(ov.work,ov.in,ov.out);
    if(rc)ov_close(rc);
}
static esp_err_t ov_send(httpd_req_t *req,const char *idx){
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    if(!card || strcmp(state,"ready"))goto miss;
    char name[96]={0},path[128];
    if(valid_name(idx) && !strncmp(idx+40,"seg_",4)){
        // A canonical owned segment name is exactly 59 bytes. Resolve it
        // independently of the rolling Flash registry, including after reboot.
        strcpy(name,idx);
    }else if(*idx && strlen(idx)<=10 && decimal(idx,strlen(idx))){
        uint32_t id=strtoul(idx,NULL,10);
        int n=spectrogram_seg_registry_snapshot(registry,WF_SEG_REG_MAX);
        for(int i=0;i<n;i++){
            const wf_seg_reg_t *r=registry+i;
            if(r->idx!=id||!ov_eligible(r))continue;
            ov_path(r,name);
            break;
        }
    }
    if(!*name)goto miss;
    struct stat st;
    path_of(path,name);
    if(stat(path,&st)||!S_ISREG(st.st_mode)||st.st_size<130)goto miss;
    strcat(name,".wfo");
    path_of(path,name);
    if(stat(path,&st)||!S_ISREG(st.st_mode)||st.st_size<59||st.st_size>512*1024+4)goto miss;
    ov.hits++;
    return send_file(req,name);
miss:
    ov.miss++;
    return reply_error(req,HTTPD_404_NOT_FOUND,"no preview");
}

static void listing(cJSON *obj,int offset,bool segments){
    DIR *d=opendir(dir);
    if(!d){fault("directory_error");return;}
    if(!strcmp(problem,"directory_error"))problem="";
    uint32_t dose_id=spectrogram_curve_id();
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
        if(md_available(e->d_name,dose_id))cJSON_AddBoolToObject(it,"dose_csv",true);
        cJSON_AddItemToArray(items,it);
        used++;
    }
    closedir(d);
}



static esp_err_t handle(httpd_req_t *req){
    char query[180]={0},name[96]={0},action[24]={0},page[12]={0};
    bool post=req->method==HTTP_POST;
    if(httpd_req_get_url_query_len(req)>0 && httpd_req_get_url_query_str(req,query,sizeof query)!=ESP_OK)
        return reply_error(req,HTTPD_400_BAD_REQUEST,"query");
    if(httpd_query_key_value(query,"name",name,sizeof name)!=ESP_OK)name[0]=0;
    httpd_query_key_value(query,"action",action,sizeof action);
    httpd_query_key_value(query,"offset",page,sizeof page);
    if(!post && !strcmp(action,"overview"))return ov_send(req,name);
    if(!post && !strcmp(action,"netstats"))return netstats(req);
    bool ok=true;
    if(post && !strcmp(action,"mount")){
        if(!card){
            char clock[8]={0};
            bool slow=httpd_query_key_value(query,"clk",clock,sizeof clock)==ESP_OK && !strcmp(clock,"10");
            cursor=0;mount_sd(slow?10000:SDMMC_FREQ_DEFAULT);
        }
        ok=card!=NULL;
    }else if(post && !strcmp(action,"eject")){
        if(stream.name[0])ok=false;
        else{eject();ok=!card;}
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
            if(!valid_name(name) && !md_request(name))return reply_error(req,HTTPD_400_BAD_REQUEST,"name");
            return send_file(req,name);
        }
    }else if(post||*name)ok=false;
    cJSON *o=cJSON_CreateObject();
    if(!o)return reply_error(req,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");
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
    cJSON_AddStringToObject(o,"dose_state","embedded");
    cJSON_AddNumberToObject(o,"dose_files",0);
    cJSON_AddNumberToObject(o,"dose_skips",0);
    cJSON_AddNumberToObject(o,"dose_errors",0);
    cJSON_AddNumberToObject(o,"last_segment",cursor);
    cJSON_AddNumberToObject(o,"overview_built",ov.built);
    cJSON_AddNumberToObject(o,"overview_failed",ov.failed);
    cJSON_AddNumberToObject(o,"overview_hits",ov.hits);
    cJSON_AddNumberToObject(o,"overview_miss",ov.miss);
    cJSON_AddNumberToObject(o,"dl_read_us",dl_read_us);
    cJSON_AddNumberToObject(o,"dl_send_us",dl_send_us);
    cJSON_AddNumberToObject(o,"dl_bytes",dl_bytes);
    cJSON_AddNumberToObject(o,"dl_files",dl_files);
    int khz=0;
    if(card && sdspi_host_get_real_freq(card->host.slot,&khz)!=ESP_OK)khz=0;
    cJSON_AddNumberToObject(o,"dl_khz",khz);
    cJSON_AddNumberToObject(o,"dl_blocks",dl_blocks);
    cJSON_AddNumberToObject(o,"dl_fallback",dl_fallback);
    cJSON_AddNumberToObject(o,"dl_dma_free",dl_dma_free);
    cJSON_AddNumberToObject(o,"dl_dma_largest",dl_dma_largest);
    cJSON_AddNumberToObject(o,"dl_dma_min_free",dl_dma_min_free);
    cJSON_AddNumberToObject(o,"dl_dma_min_largest",dl_dma_min_largest);
    cJSON_AddNumberToObject(o,"dl_dma_low_free",dl_dma_low_free);
    cJSON_AddNumberToObject(o,"dl_dma_small_block",dl_dma_small_block);
    cJSON_AddNumberToObject(o,"dl_dma_alloc_fail",dl_dma_alloc_fail);
    cJSON_AddNumberToObject(o,"dl_max_read_us",dl_max_read);
    cJSON_AddNumberToObject(o,"dl_max_send_us",dl_max_send);
    cJSON_AddBoolToObject(o,"overview_busy",ov.out!=NULL);
    cJSON_AddBoolToObject(o,"ring",ring);
    if(seconds_left)cJSON_AddNumberToObject(o,"remaining_s",seconds_left);
    char *json=cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if(!json)return reply_error(req,HTTPD_500_INTERNAL_SERVER_ERROR,"memory");
    httpd_resp_set_type(req,"application/json");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    return reply_json(req,json);
}
// Keep accepted downloads in order even when the next client request beats
// the previous terminal ACK. These jobs already consume admission credits.
// No card descriptor, preview hit, or DMA allocation until actual dispatch.
static sd_job_t waiting[SD_JOBS];
static unsigned waiting_count;
static bool needs_stream(const sd_job_t *j){
    if(j->ram)return true;
    if(j->req->method!=HTTP_GET)return false;
    char query[180],name[96],action[24]={0};
    if(httpd_req_get_url_query_str(j->req,query,sizeof query)!=ESP_OK)return false;
    httpd_query_key_value(query,"action",action,sizeof action);
    if(!strcmp(action,"overview"))return true;
    return strcmp(action,"netstats") &&
        httpd_query_key_value(query,"name",name,sizeof name)==ESP_OK && name[0];
}
static void dispatch(const sd_job_t *j){
    if(j->ram)ramtest(j->req);
    else handle(j->req);
}
static void service_job(const sd_job_t *j){
    if(j->ack)returned(j);
    else if(stream.busy && needs_stream(j)){
        // At most SD_JOBS-1 can wait because the current stream counts too.
        waiting[waiting_count++]=*j;
    }else dispatch(j);
    while(!stream.busy && waiting_count){
        sd_job_t next=waiting[0];
        waiting_count--;
        memmove(waiting,waiting+1,waiting_count*sizeof(*waiting));
        dispatch(&next);
    }
    pump_stream();
}
static void worker(void *arg){
    int64_t next_log=0,next_snap=0,next_sync=0;
    mount_sd(SDMMC_FREQ_DEFAULT);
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
        if(card && !stream.name[0] && !strcmp(state,"ready") && !uxQueueMessagesWaiting(requests)){
            // Generate previews between user requests.
            ov_tick(now);

        }
        publish();
        sd_job_t job;
        if(xQueueReceive(requests,&job,ov.out && !stream.name[0] ? 1 : pdMS_TO_TICKS(1000))){
            service_job(&job);
        }
    }
}
esp_err_t sd_request(httpd_req_t *req){
    if(req->method==HTTP_POST && !web_csrf_check(req))return ESP_FAIL;
    sd_job_t job={0};
    char query[32];
    job.ram=req->method==HTTP_GET && httpd_req_get_url_query_str(req,query,sizeof query)==ESP_OK &&
            !strcmp(query,"action=ramtest");
    portENTER_CRITICAL(&info_lock);
    bool busy=!requests || admitted>=SD_JOBS || (job.ram && ram_pending);
    if(!busy){
        admitted++;
        if(job.ram)ram_pending=true;
    }
    portEXIT_CRITICAL(&info_lock);
    if(!busy){
        bool started=httpd_req_async_handler_begin(req,&job.req)==ESP_OK;
        if(started){
            if(xQueueSend(requests,&job,0)==pdTRUE)return ESP_OK;
            httpd_resp_send_err(job.req,HTTPD_500_INTERNAL_SERVER_ERROR,"busy");
            httpd_req_async_handler_complete(job.req);
        }
        portENTER_CRITICAL(&info_lock);
        admitted--;
        if(job.ram)ram_pending=false;
        portEXIT_CRITICAL(&info_lock);
        if(started)return ESP_OK;
    }
    httpd_resp_set_status(req,"503 Service Unavailable");
    return httpd_resp_sendstr(req,"SD busy");
}
void sd_archive_init(void){
    buf=heap_caps_malloc(BLOCK,MALLOC_CAP_SPIRAM);
    snap=heap_caps_malloc(sizeof(*snap),MALLOC_CAP_SPIRAM);
    registry=heap_caps_malloc(WF_SEG_REG_MAX*sizeof(*registry),MALLOC_CAP_SPIRAM);
    for(unsigned i=0;i<SD_SLOTS;i++){
        payload[i]=heap_caps_malloc(BLOCK,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(!payload[i])goto fail;
    }
    if(!buf||!snap||!registry)goto fail;
    requests=xQueueCreate(SD_JOBS+SD_SLOTS,sizeof(sd_job_t));
    replies=xQueueCreate(SD_JOBS+SD_SLOTS,sizeof(tx_msg_t));
    if(!requests || !replies)goto fail;
    TaskHandle_t tx=NULL;
    if(xTaskCreatePinnedToCore(sender,"sd_tx",6144,NULL,4,&tx,1)!=pdPASS)goto fail;
    if(xTaskCreate(worker,"sd_archive",10240,NULL,3,NULL)==pdPASS)return;
    vTaskDelete(tx);
fail:
    if(requests)vQueueDelete(requests);
    if(replies)vQueueDelete(replies);
    requests=replies=NULL;
    for(unsigned i=0;i<SD_SLOTS;i++)heap_caps_free(payload[i]);
    heap_caps_free(buf);heap_caps_free(snap);heap_caps_free(registry);
    state="memory_error";publish();
}
