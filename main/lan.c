// Waveshare ESP32-S3-ETH. SPI2 belongs to the microSD reader.
// Wi-Fi STA stays associated. Let esp-netif arbitrate so link loss
// automatically restores the remaining interface without pinning a route.
#include "lan.h"
#include "esp_event.h"
#include "esp_eth.h"
#include "esp_cpu.h"
#include "esp_eth_netif_glue.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

#define TAG "lan"
#define LOG_N 8
typedef struct {
    const char *state;
    bool link, ready;
    int8_t mac_init_core;
    esp_err_t error;
    esp_netif_t *net;
    uint32_t transitions;
    struct {const char *state; uint32_t second;} history[LOG_N];
} lan_state_t;
static lan_state_t status={.state="off",.mac_init_core=-1};
static portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
static esp_eth_handle_t driver;

static void change(const char *state, bool link, bool ready, esp_err_t err) {
    uint32_t now=(uint32_t)(esp_timer_get_time()/1000000);
    portENTER_CRITICAL(&mux);
    status.link=link;
    status.ready=ready;
    status.error=err;
    status.state=state;
    unsigned i=status.transitions++%LOG_N;
    status.history[i].state=state;
    status.history[i].second=now;
    portEXIT_CRITICAL(&mux);
    ESP_LOGI(TAG, "%s (%s)",state,esp_err_to_name(err));
}
bool lan_online(void) {
    portENTER_CRITICAL(&mux);
    bool ok=status.ready;
    portEXIT_CRITICAL(&mux);
    return ok;
}
static void event(void *arg,esp_event_base_t base,int32_t id,void *data) {
    if(base==ETH_EVENT) {
        if(!data || *(esp_eth_handle_t *)data!=driver)return;
        switch(id) {
        case ETHERNET_EVENT_START:
        case ETHERNET_EVENT_DISCONNECTED: change("no_link",false,false,ESP_OK);break;
        case ETHERNET_EVENT_CONNECTED: change("dhcp",true,false,ESP_OK);break;
        case ETHERNET_EVENT_STOP: change("stopped",false,false,ESP_OK);break;
        }
    } else if(id==IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *ip=data;
        if(ip && ip->esp_netif==arg && ip->ip_info.ip.addr && esp_netif_is_netif_up(arg))
            change("online",true,true,ESP_OK);
    } else if(id==IP_EVENT_ETH_LOST_IP && lan_online()) {
        esp_netif_ip_info_t info={0};
        if(!esp_netif_is_netif_up(arg))change("no_link",false,false,ESP_OK);
        else if(esp_netif_get_ip_info(arg,&info)!=ESP_OK||!info.ip.addr)
            change("dhcp",true,false,ESP_OK);
    }
}

static void start(void *unused) {
    esp_netif_t *net=NULL;
    esp_eth_netif_glue_handle_t glue=NULL;
    esp_eth_mac_t *mac=NULL;
    esp_eth_phy_t *phy=NULL;
    bool bus_ok=false, eth_cb=false, got_cb=false, lost_cb=false;
    spi_bus_config_t bus={.mosi_io_num=11,.miso_io_num=12,.sclk_io_num=13,
        .quadwp_io_num=-1,.quadhd_io_num=-1,.max_transfer_sz=4096};
    spi_device_interface_config_t dev={.mode=0,.clock_speed_hz=20000000,
        .spics_io_num=14,.queue_size=8};
    eth_w5500_config_t chip=ETH_W5500_DEFAULT_CONFIG(SPI3_HOST,&dev);
    chip.int_gpio_num=10;
    eth_mac_config_t mc=ETH_MAC_DEFAULT_CONFIG();
    mc.flags |= ETH_MAC_FLAG_PIN_TO_CORE; // W5500 RX inherits the lan_start core.
    eth_phy_config_t pc=ETH_PHY_DEFAULT_CONFIG();
    pc.phy_addr=1;
    pc.reset_gpio_num=9;
    esp_netif_inherent_config_t base=ESP_NETIF_INHERENT_DEFAULT_ETH();
    base.route_prio=150; // IDF 5.4.4 STA default is 100
    esp_netif_config_t cfg=ESP_NETIF_DEFAULT_ETH();
    cfg.base=&base;
    uint8_t addr[6];
    esp_err_t err=gpio_install_isr_service(0);
#define TRY(call) do {err=(call);if(err!=ESP_OK){ESP_LOGE(TAG,"%s: %s",#call,esp_err_to_name(err));goto fail;}} while(0)
    if(err!=ESP_OK && err!=ESP_ERR_INVALID_STATE)goto fail;
    TRY(spi_bus_initialize(SPI3_HOST,&bus,SPI_DMA_CH_AUTO));
    bus_ok=true;
    mac=esp_eth_mac_new_w5500(&chip,&mc);
    if(mac){
        portENTER_CRITICAL(&mux);
        status.mac_init_core=(int8_t)esp_cpu_get_core_id();
        portEXIT_CRITICAL(&mux);
    }
    phy=esp_eth_phy_new_w5500(&pc);
    if(!mac||!phy){err=ESP_ERR_NO_MEM;goto fail;}
    esp_eth_config_t eth=ETH_DEFAULT_CONFIG(mac,phy);
    TRY(esp_eth_driver_install(&eth,&driver));
    TRY(esp_read_mac(addr,ESP_MAC_ETH));
    TRY(esp_eth_ioctl(driver,ETH_CMD_S_MAC_ADDR,addr));
    net=esp_netif_new(&cfg);
    if(!net){err=ESP_ERR_NO_MEM;goto fail;}
    glue=esp_eth_new_netif_glue(driver);
    if(!glue){err=ESP_ERR_NO_MEM;goto fail;}
    TRY(esp_netif_attach(net,glue));
    TRY(esp_netif_set_hostname(net,"atomspectra-lan"));
    TRY(esp_event_handler_register(ETH_EVENT,ESP_EVENT_ANY_ID,event,net));
    eth_cb=true;
    TRY(esp_event_handler_register(IP_EVENT,IP_EVENT_ETH_GOT_IP,event,net));
    got_cb=true;
    TRY(esp_event_handler_register(IP_EVENT,IP_EVENT_ETH_LOST_IP,event,net));
    lost_cb=true;
    TRY(esp_eth_start(driver));
    portENTER_CRITICAL(&mux);
    status.net=net;
    portEXIT_CRITICAL(&mux);
    vTaskDelete(NULL);
    return;
fail:
    if(lost_cb)esp_event_handler_unregister(IP_EVENT,IP_EVENT_ETH_LOST_IP,event);
    if(got_cb)esp_event_handler_unregister(IP_EVENT,IP_EVENT_ETH_GOT_IP,event);
    if(eth_cb)esp_event_handler_unregister(ETH_EVENT,ESP_EVENT_ANY_ID,event);
    if(glue)esp_eth_del_netif_glue(glue);
    if(net)esp_netif_destroy(net);
    if(!driver||esp_eth_driver_uninstall(driver)==ESP_OK){
        driver=NULL;
        if(mac)mac->del(mac);
        if(phy)phy->del(phy);
        if(bus_ok)spi_bus_free(SPI3_HOST);
    }
    change("error",false,false,err);
    vTaskDelete(NULL);
#undef TRY
}
void lan_init(void) {
    change("starting",false,false,ESP_OK);
    if(xTaskCreatePinnedToCore(start,"lan_start",6144,NULL,4,NULL,1)!=pdPASS)
        change("error",false,false,ESP_ERR_NO_MEM);
}

// Reconcile the rare case of a lease expiring with PHY still up.
// IDF's manual default persists. Only use it for a real mismatch and
// re-evaluate both live interfaces every main-loop tick thereafter.
static bool usable(esp_netif_t *net) {
    esp_netif_ip_info_t info={0};
    return net && esp_netif_is_netif_up(net) &&
           esp_netif_get_ip_info(net,&info)==ESP_OK && info.ip.addr;
}
void lan_reconcile(void) {
    portENTER_CRITICAL(&mux);
    esp_netif_t *net=status.net;
    bool link=status.link, ready=status.ready;
    portEXIT_CRITICAL(&mux);
    if(!net)return;
    bool ok=link && usable(net);
    if(link && ready!=ok)change(ok?"online":"dhcp",true,ok,ESP_OK);
    esp_netif_t *sta=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_t *want=ok?net:(usable(sta)?sta:NULL);
    if(want && esp_netif_get_default_netif()!=want)
        esp_netif_set_default_netif(want);
}

static void add_ip(cJSON *root,const char *key,esp_netif_t *net) {
    esp_netif_ip_info_t info={0};
    char ip[16]="";
    if(net && esp_netif_is_netif_up(net) && esp_netif_get_ip_info(net,&info)==ESP_OK && info.ip.addr)
        snprintf(ip,sizeof ip,IPSTR,IP2STR(&info.ip));
    cJSON_AddStringToObject(root,key,ip);
}
void lan_summary(cJSON *obj) {
    portENTER_CRITICAL(&mux);
    lan_state_t s=status;
    portEXIT_CRITICAL(&mux);
    esp_netif_t *sta=esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_t *active=esp_netif_get_default_netif();
    cJSON_AddStringToObject(obj,"eth_state",s.state);
    cJSON_AddNumberToObject(obj,"eth_mac_init_core",s.mac_init_core);
    cJSON_AddBoolToObject(obj,"eth_link",s.link);
    cJSON_AddBoolToObject(obj,"eth_connected",s.ready);
    cJSON_AddStringToObject(obj,"eth_error",s.error?esp_err_to_name(s.error):"");
    add_ip(obj,"eth_ip",s.ready?s.net:NULL);
    add_ip(obj,"wifi_ip",sta);
    cJSON_AddStringToObject(obj,"net_primary",active && active==s.net && s.ready?"lan":
        active && active==sta && esp_netif_is_netif_up(sta)?"wifi":"none");
    cJSON *a=cJSON_AddArrayToObject(obj,"eth_events");
    if(!a)return;
    unsigned n=s.transitions<LOG_N?s.transitions:LOG_N;
    for(unsigned j=0;j<n;j++){
        unsigned i=(s.transitions-1-j)%LOG_N;
        cJSON *o=cJSON_CreateObject();
        if(!o)break;
        cJSON_AddNumberToObject(o,"uptime_s",s.history[i].second);
        cJSON_AddStringToObject(o,"state",s.history[i].state);
        cJSON_AddItemToArray(a,o);
    }
}
