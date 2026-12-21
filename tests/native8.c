#include "wf_v7_store.h"
#include "wf_v7_read.h"
#include <stdlib.h>
#include <assert.h>
void *heap_caps_malloc(size_t n,uint32_t c){(void)c;return malloc(n);}
void heap_caps_free(void *p){free(p);}
static int sync_ok(FILE*f,void*x){(void)x;return fflush(f);}
static uint8_t work[WF_V7_WORK_BYTES],packed[WF_V7_PACK_BYTES(8192)];
static uint16_t bins[8192],out[8192];
int main(void){
  aswf8_writer w={0}; uint8_t id[16]={7};
  FILE *f=fopen("g64.aswf","w+b"); assert(f);
  assert(!aswf8_create_native(&w,f,8192,31,id,sync_ok,NULL));
  long first=0;
  for(unsigned i=0;i<520;i++){
    bins[71]=i;
    uint8_t code;
    uint32_t n=wf_v7_pack_row(bins,8192,packed,sizeof packed,&code);
    assert(code==64);
    aswf8_row r={100000000LL+50000000LL*i,5000000,1,i,code,packed,n};
    if(!i){assert(wf_v8_append_sync(&w,&r,12,NAN,work,sizeof work)==ASWF8_E_ARG);}
    assert(!wf_v8_append_sync(&w,&r,i%3==2?0:i%3?2:12,i*0.125f,work,sizeof work));
    if(!i)first=ftell(f)-12;
  }
  assert(fwrite("ROW8",1,4,f)==4);aswf8_abort(&w);
  assert(wf_v8_recover_file("g64.aswf"));
  f=fopen("g64.aswf","r+b");wf_v7_cursor_t c;
  assert(f && wf_v7_read_open(f,&c)&&c.major==8);
  for(unsigned i=0;i<520;i++){
    assert(wf_v7_read_next(f,&c,out,8192,NULL)==1);
    bins[71]=i;assert(!memcmp(out,bins,sizeof bins));
    if(i%3!=2){
      uint8_t t[8];float value;
      assert(!fseek(f,-12,SEEK_CUR)&&fread(t,1,8,f)==8&&!fseek(f,4,SEEK_CUR));
      memcpy(&value,t+4,4);
      assert(value==i*0.125f&&t[0]==(i%3?2:12)&&t[1]==0&&t[2]==4&&t[3]==0);
    }
  }
  assert(!wf_v7_read_next(f,&c,NULL,0,NULL)&&c.completed&&c.rows==520);
  FILE *saved=fopen("fixture.aswf","wb"); assert(saved); rewind(f);
  for(int ch;(ch=fgetc(f))!=EOF;) assert(fputc(ch,saved)==ch);
  assert(!ferror(f)&&!fclose(saved));
  assert(!fseek(f,first+4,SEEK_SET)&&fputc(1,f)==1);
  assert(wf_v7_read_open(f,&c)&&wf_v7_read_next(f,&c,NULL,0,NULL)==-1);
  assert(!fseek(f,4,SEEK_SET)&&fputc(7,f)==7&&!wf_v7_read_open(f,&c));fclose(f);
  puts("PASS 520 G64 rows x 8192, torn tail recovery, dose tags 2/12/absent, CRC, major mismatch");
}
