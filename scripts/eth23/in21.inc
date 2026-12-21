// One supported vendor interface. State tied to the allocation of its cdc_dev.
#include "in21.h"
extern int64_t esp_timer_get_time(void);
typedef struct {
    cdc_dev_t dev;
    usb_transfer_t *second;
    int64_t event;
    bool dual_mode;
    bool stop;
    bool tracking;
    bool dual_active;
    uint32_t prior;
    unsigned expected;
} in21_device;
static portMUX_TYPE in21_mux = portMUX_INITIALIZER_UNLOCKED;
static in21_stats totals;
static int configured;
void in21_snapshot(in21_stats *out) {
    portENTER_CRITICAL(&in21_mux);
    *out=totals;
    portEXIT_CRITICAL(&in21_mux);
}
void in21_ready(int ready) {__atomic_store_n(&configured,ready,__ATOMIC_RELEASE);}
void in21_dispatch(usb_transfer_t *t,int64_t stamp) {
    if(t->callback==in_xfer_cb) ((in21_device *)t->context)->event=stamp;
}
static void in21_depth(unsigned n,bool fallback) {
    portENTER_CRITICAL(&in21_mux);
    totals.depth=n;
    if(fallback) ++totals.fallback;
    portEXIT_CRITICAL(&in21_mux);
}
static void in21_start(in21_device *p) {
    // Only called after the first submission succeeded. No outstanding B on failure.
    if(p->stop) return;
    p->tracking=false;
    p->dual_active=false;
    p->prior=0;
    bool dual=p->second && usb_host_transfer_submit(p->second)==ESP_OK;
    p->dual_active=dual;
    in21_depth(dual?2:1,!dual);
}
static void in21_fault(in21_device *p,int error) {
    p->stop=true;
    portENTER_CRITICAL(&in21_mux);
    ++totals.errors;
    totals.depth=0;
    portEXIT_CRITICAL(&in21_mux);
    if(p->dev.notif.cb) {
        const cdc_acm_host_dev_event_data_t ev={.type=CDC_ACM_HOST_ERROR,.data.error=error};
        p->dev.notif.cb(&ev,p->dev.cb_arg);
    }
}
static void in21_complete(in21_device *p,usb_transfer_t *t) {
    const int64_t start=esp_timer_get_time();
    const int64_t event=p->event;
    p->event=0;
    cdc_dev_t *d=&p->dev;
    if(p->stop || !d->data.in_cb || t->status==USB_TRANSFER_STATUS_CANCELED ||
       t->status==USB_TRANSFER_STATUS_NO_DEVICE) {
        portENTER_CRITICAL(&in21_mux);
        ++totals.cancelled;
        portEXIT_CRITICAL(&in21_mux);
        return;
    }
    if(t->status!=USB_TRANSFER_STATUS_COMPLETED) {in21_fault(p,t->status);return;}
    const unsigned slot=t==p->second;
    if(p->dual_active && p->tracking && p->expected!=slot) {
        portENTER_CRITICAL(&in21_mux);
        ++totals.order_errors;
        portEXIT_CRITICAL(&in21_mux);
        in21_fault(p,ESP_ERR_INVALID_STATE);
        return;
    }
    p->tracking=p->dual_active;
    p->expected=1-slot;
    unsigned oe=0;
    for(size_t i=1;i<t->actual_num_bytes;i+=64) if(t->data_buffer[i]&2) ++oe;
    const int ready=__atomic_load_n(&configured,__ATOMIC_ACQUIRE);
    if(oe) {
        portENTER_CRITICAL(&in21_mux);
        if(ready) totals.oe_run+=oe; else totals.oe_boot+=oe;
        totals.oe_phase=ready;
        totals.oe_prior_rearm_us=p->prior;
        totals.oe_last_us=start;
        totals.oe_wait_us=event>0 && event<=start ? (uint32_t)(start-event) : 0;
        totals.oe_rearm_us=0;
        totals.oe_slot=slot;
        portEXIT_CRITICAL(&in21_mux);
    }
    const int64_t before=esp_timer_get_time();
    // The FTDI consumer always consumes the whole buffer. Never concatenate across slots.
    if(!d->data.in_cb(t->data_buffer,t->actual_num_bytes,d->cb_arg)) {
        in21_fault(p,ESP_ERR_INVALID_STATE);return;
    }
    const int64_t after=esp_timer_get_time();
    if(p->stop || !d->data.in_cb) return;
    esp_err_t rc=usb_host_transfer_submit(t);
    const int64_t end=esp_timer_get_time();
    if(rc!=ESP_OK) {in21_fault(p,rc);return;}
    // Do not dereference t after resubmission.
    portENTER_CRITICAL(&in21_mux);
    if(slot) ++totals.done_b; else ++totals.done_a;
    totals.wait_us=0;
    totals.rearm_us=0;
    if(event>0 && event<=start) {
        ++totals.event_samples;
        totals.wait_us=(uint32_t)(start-event);
        totals.rearm_us=(uint32_t)(end-event);
        if(totals.wait_us>totals.wait_max_us) totals.wait_max_us=totals.wait_us;
        if(totals.rearm_us>totals.rearm_max_us) totals.rearm_max_us=totals.rearm_us;
        if(totals.rearm_us>=4000) ++totals.over_4ms;
    } else ++totals.batch_extra;
    totals.callback_us=(uint32_t)(after-before);
    totals.submit_us=(uint32_t)(end-after);
    if(totals.callback_us>totals.callback_max_us) totals.callback_max_us=totals.callback_us;
    if(totals.submit_us>totals.submit_max_us) totals.submit_max_us=totals.submit_us;
    p->prior=totals.rearm_us;
    if(oe) totals.oe_rearm_us=totals.rearm_us;
    portEXIT_CRITICAL(&in21_mux);
}
