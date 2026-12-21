#include <assert.h>
#include "sho_diag.h"

int main(void)
{
    sho_diag_t d = {0};
    const uint64_t t = UINT64_C(5000000000);
#define EV(k,dt) sho_diag_event(&d, ST_##k, 0, t + (dt))
    EV(HIST_START,0);
    EV(AUTO_BEGIN,1);
    EV(COLLECTING,2);
    assert(sho_diag_snapshot(d,t+3).state == SHO_PENDING);
    assert(!sho_diag_snapshot(d,t+3).ack);
    EV(AUTO_END,4);
    EV(COLLECTING,5);
    EV(HIST_LAST,6);
    EV(COMMIT,7);
    assert(d.ack == t+2 && !d.hist && !d.commit);
    EV(HIST_START,8);
    EV(HIST_LAST,9);
    EV(COMMIT,10);
    assert(d.hist == t+8 && d.commit == t+10 && d.state == SHO_COMPLETE);
    EV(AUTO_BEGIN,11);
    assert(!d.ack && !d.hist && !d.commit);
    EV(HIST_START,12);
    EV(COMMIT,13);
    sho_diag_event(&d, ST_AUTO_END, 1, t+14);
    assert(d.state == SHO_TX_ERROR && !d.commit && !d.hist);
    EV(AUTO_BEGIN,20);
    EV(AUTO_END,21);
    EV(MANUAL_BEGIN,22);
    EV(COLLECTING,23);
    EV(HIST_START,24);
    EV(COMMIT,25);
    assert(d.state == SHO_INTERRUPTED && !d.ack && !d.hist && !d.commit);
    EV(AUTO_BEGIN,30);
    sho_diag_interrupt(&d,t+31);
    EV(AUTO_END,32);
    EV(HIST_START,33);
    assert(d.state == SHO_INTERRUPTED && !d.hist);
    EV(AUTO_BEGIN,40);
    EV(AUTO_END,41);
    EV(COLLECTING,40+SHO_DIAG_ACK_US);
    EV(HIST_START,600000);
    EV(HIST_START,1600000);
    EV(COMMIT,1900000);
    assert(!d.ack && d.hist == t+600000 && !d.commit && d.state == SHO_MISSED);
    EV(AUTO_BEGIN,2000000);
    EV(AUTO_END,2000001);
    EV(HIST_START,2100000);
    assert(sho_diag_snapshot(d,t+5000000).state == SHO_EXPIRED);
    EV(COMMIT,5000000);
    assert(!d.commit && !strcmp(sho_diag_name(d.state),"expired"));
    puts("sho_diag: OK");
    return 0;
}
