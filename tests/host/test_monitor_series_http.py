"""Exercise the production HTTP handler using deterministic ring data and a fake socket."""
import json,subprocess,pathlib,hashlib
s=(pathlib.Path(__file__).resolve().parents[2]/"main/web_server.c").read_text(encoding="utf8")
i=s.index("#define MON_SERIES_CHUNK")
j=s.index("static esp_err_t handle_reset(",i)
code=r"""
#include <assert.h>
#include <stddef.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdio.h>
#include <math.h>
typedef int esp_err_t;
typedef const char httpd_req_t;
typedef struct __attribute__((packed)){uint32_t end_sec,counts;uint16_t dur;int16_t t_dc;}monitor_sample_t;
static bool fallback;
#define ESP_OK 0
#define ESP_FAIL -1
#define MON_T_NONE INT16_MIN
#define httpd_resp_set_type(r,t) ((void)0)
#define httpd_resp_send_err(r,c,t) ((void)0)
#define heap_caps_malloc(n,c) (fallback?NULL:malloc(n))
#define httpd_req_get_url_query_str(r,q,n) (snprintf(q,n,"%s",r),0)
static int httpd_query_key_value(char *q,const char *k,char *v,size_t n){
    char *p=strstr(q,k);if(!p)return -1;
    p+=strlen(k)+1;size_t len=strcspn(p,"&");
    if(len>=n)return -1;
    memcpy(v,p,len);v[len]='\0';return 0;
}
static void httpd_resp_send_chunk(httpd_req_t *r,char *p,int n){
    (void)r;assert(n<2048);
    if(n)fwrite(p,1,n,stdout);else puts("");
}
static size_t monitor_copy_since_dose(uint32_t since,monitor_sample_t *out,size_t cap,
        uint32_t *first,uint32_t *next,uint32_t *epoch,float *dose){
    *epoch=8;*first=since+1;*next=*first+cap;
    for(size_t i=0;i<cap;i++){
        out[i]=(monitor_sample_t){.end_sec=i,.counts=UINT32_MAX,.dur=65535,.t_dc=i%2?-14:MON_T_NONE};
        if(dose)dose[i]=i%3==0?NAN:i%3==1?0:0.0625f;
    }
    return cap;
}
""" +s[i:j]+r"""
int main(void){
    assert(!handle_monitor_series("since=234"));
    assert(!handle_monitor_series("since=234&dose=0"));
    assert(!handle_monitor_series("since=234&dose=1"));
    fallback=true;
    assert(!handle_monitor_series("dose=1&since=234"));
}
"""
def run(*args,data=None):
    return subprocess.run(args,input=data,stdout=subprocess.PIPE,check=True,timeout=90).stdout
import tempfile
path=tempfile.mkdtemp(prefix="wf-monitor-")+"/series-"+hashlib.sha256(code.encode()).hexdigest()[:12]

run('gcc','-pipe','-O1','-Werror','-Wall','-Wextra','-fsanitize=address,undefined','-fno-sanitize-recover=all','-no-pie','-x','c','-','-o',path,data=code.encode())
rows=run(path).splitlines()
assert len(rows)==4 and rows[0]==rows[1]
for line,extra,n in zip(rows,[False,False,True,True],[2000,2000,2000,300]):
    obj=json.loads(line)
    assert obj['epoch']==8 and obj['first_seq']==235 and obj['next_seq']==235+n
    assert len(obj['samples'])==n
    for i,item in enumerate(obj['samples']):
        assert item==[i,65535,4294967295,-1.4 if i%2 else None]+([[None,0,0.0625][i%3]] if extra else [])
print('PASS HTTP 6300 rows, four/five fields, missing and zero, legacy=0, fallback',path)
