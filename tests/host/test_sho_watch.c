#include "sho_watch.h"
#include <assert.h>
#include <stdio.h>

static void test_window(uint32_t base)
{
    sho_watch_t w = {0};
    sho_test_t t = {0};
    uint32_t ts = 0;
#define OBS(dt,n) sho_test_observe(&t,&w,base+(dt),n,7,ACQ_INTENT_RUN,true)
#define TICK(dt,n) sho_poll(&w,base+(dt),OBS(dt,n),7,ACQ_INTENT_RUN,true,base,&ts)
#define START(dt) sho_test_start(&t,&w,base+(dt),7,3,ACQ_INTENT_RUN,true)
    assert(!TICK(0,0));
    assert(!TICK(1000,1));
    assert(!TICK(2000,2));
    assert(!sho_test_start(&t,&w,base+2100,7,2,ACQ_INTENT_RUN,true));
    assert(!TICK(3000,3));
    assert(!sho_test_start(&t,&w,base+3100,7,3,ACQ_INTENT_RUN,false));
    assert(!sho_test_start(&t,&w,base+3100,7,3,ACQ_INTENT_STOP,true));
    assert(!sho_test_start(&t,&w,base+3100,8,3,ACQ_INTENT_RUN,true));
    assert(START(3100));
    assert(!START(3150) && t.started == base+3100);
    assert(!TICK(4000,4) && t.hidden == 1 && w.commits == 3 && t.real == 4);
    assert(!TICK(5099,5));
    assert(TICK(5100,5));
    sho_requested(&w,base+5100);
    assert(!TICK(6099,6) && t.active && t.hidden == 3);
    assert(!TICK(6100,6) && !t.active && !t.cancelled && t.finished == base+6100);
    assert(w.commits == 6 && !sho_test_start(&t,&w,base+6101,7,6,ACQ_INTENT_RUN,true));
    assert(!TICK(7099,7));
    t.cooling = false;
    assert(!sho_test_start(&t,&w,base+7200,7,7,ACQ_INTENT_RUN,true));
    w.cooling = false;
    assert(sho_test_start(&t,&w,base+7200,7,7,ACQ_INTENT_RUN,true));
    assert(sho_test_observe(&t,&w,base+7400,7,8,ACQ_INTENT_RUN,true) == 7);
    assert(!t.active && t.cancelled && t.finished == base+7400);
    t.active = true;
    sho_test_end(&t,base+7500); // disconnect
    assert(!t.active && t.cancelled && t.finished == base+7500);
#undef OBS
#undef TICK
#undef START
}

int main(void)
{
    test_window(0);
    test_window(UINT32_MAX - 4300);
    sho_watch_t w = {0};
    uint32_t ts = 0;
#define POLL(t,c,g,i,r,x) sho_poll(&w,t,c,g,i,r,x,&ts)
#define RUN(t,c) POLL(t,c,1,ACQ_INTENT_RUN,true,1000)
    assert(!RUN(1000,10));
    assert(!RUN(2999,10));
    assert(RUN(3000,10));
    sho_requested(&w,3000);
    assert(!RUN(5000,10));
    assert(!RUN(33000,10)); // no further request until a new complete sweep
    assert(!RUN(33050,11) && ts == 33050);
    assert(!RUN(35049,11));
    assert(!POLL(35050,11,1,ACQ_INTENT_RUN,true,35000)); // -inf
    assert(RUN(35600,11));
    sho_requested(&w,35600);
    assert(!RUN(35601,12));
    assert(!RUN(37601,12));
    assert(!RUN(65599,12));
    assert(RUN(65600,12));
    assert(!POLL(65601,12,2,ACQ_INTENT_RUN,true,1000)); // reset generation
    assert(!POLL(67600,12,2,ACQ_INTENT_RUN,true,1000));
    assert(!POLL(67601,12,2,ACQ_INTENT_STOP,true,1000));
    assert(!POLL(80000,12,2,ACQ_INTENT_UNKNOWN,true,1000));
    assert(!POLL(90000,12,2,ACQ_INTENT_RUN,false,1000)); // TCP/disconnect
    assert(!RUN(95000,12));
    assert(!RUN(96000,13));
    assert(!RUN(97000,14));
    assert(!RUN(98999,14));
    assert(RUN(99000,14));
    w = (sho_watch_t){0};
    assert(!RUN(UINT32_MAX - 999,UINT32_MAX));
    assert(!RUN(999,UINT32_MAX));
    assert(POLL(1000,UINT32_MAX,1,ACQ_INTENT_RUN,true,UINT32_MAX - 20));
    assert(!RUN(1001,0) && ts == 1001);
    puts("sho_watch: OK");
    return 0;
}
