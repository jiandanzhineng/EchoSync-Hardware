#include "echo_ble_ota.h"

#include <stdlib.h>
#include <string.h>
#include <sys/lock.h>

#include "app_state.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "i2s_audio.h"
#include "mbedtls/sha256.h"
#include "miniz.h"

// Hardware's 00FF / FF05 / FF06 wire format, adapted to NimBLE.
enum { START=1, FINISH, SYNC, ABORT, LINK, READY=0x81, ACK, DONE, LINK_INFO };
enum { OTA_OK, RECOVERY, NO_MEM, BEGIN_ERROR, BAD_PARAM, OTA_BUSY, NOT_ARMED,
       BAD_SHA=0x10, BAD_SIZE, BAD_ZLIB, BAD_IMAGE, BAD_BOOT, BAD_WRITE, WRONG_DEVICE,
       ABORTED=0xfe };
enum { COMPRESSED=1, SEQUENTIAL=2, FAST_LINK=4, WINDOW=8192, MAX_PACKET=512 };
typedef enum { IDLE, BEGIN, RECEIVE, FLUSH, VERIFY, COMMIT, CLEANUP } phase_t;

static const char *TAG = "EchoBLEOTA";
static _lock_t lock;
static TaskHandle_t worker;
static uint16_t ctrl_handle, subscriber = BLE_HS_CONN_HANDLE_NONE;
static uint16_t owner = BLE_HS_CONN_HANDLE_NONE;
static uint16_t armed_conn = BLE_HS_CONN_HANDLE_NONE;
static phase_t phase;
static int64_t armed_until, started, activity;
static bool cancelled, abort_reply, sync_ack, retry_ack, finish_queued, drop_pending, usb_console_ready;
static uint16_t fill, window, drops;
static uint32_t raw_size, wire_size, wire_done, raw_done;
static uint8_t flags, wanted_sha[32];
static uint8_t *buffer;
static const esp_partition_t *target;
static esp_ota_handle_t handle;
static bool writer, sha_live, inflate_done, audio_paused;
static mbedtls_sha256_context sha;
static tinfl_decompressor *inflator;
static uint8_t *dictionary;
static size_t dict_offset;

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p+2) << 16; }
static void put16(uint8_t *p, uint16_t n) { p[0]=n; p[1]=n>>8; }
static void put32(uint8_t *p, uint32_t n) { put16(p,n); put16(p+2,n>>16); }

static void notify(uint16_t conn, uint8_t event, uint8_t status,
                   uint32_t a, uint32_t b)
{
    _lock_acquire(&lock);
    uint16_t drop_count=drops;
    bool subscribed = conn == subscriber;
    _lock_release(&lock);
    if (!subscribed) return;
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) != 0) return;
    uint8_t out[20] = {event, status};
    uint16_t len;
    switch (event) {
    case READY:
        len=20; put16(out+2,ble_att_mtu(conn)); put16(out+4,a);
        put16(out+8,desc.conn_itvl); put32(out+10,b); put32(out+14,esp_get_free_heap_size()); break;
    case ACK:
        len=16; put32(out+2,a); put32(out+6,b); put16(out+12,drop_count);
        put16(out+14,desc.conn_itvl); break;
    case DONE:
        len=18; put32(out+2,a); put32(out+10,esp_get_minimum_free_heap_size()); break;
    default:
        len=14; put16(out+2,ble_att_mtu(conn)); put16(out+6,desc.conn_itvl);
        put32(out+10,esp_get_free_heap_size()); break;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(out,len);
    if (om) (void)ble_gatts_notify_custom(conn,ctrl_handle,om);
}

static bool interrupted(void)
{
    _lock_acquire(&lock);
    bool stop = cancelled;
    _lock_release(&lock);
    return stop || !app_state_usb_present() || app_state_sleep_pending();
}

static void cleanup(void)
{
    _lock_acquire(&lock);
    phase=CLEANUP;
    owner=BLE_HS_CONN_HANDLE_NONE;
    _lock_release(&lock);
    if (writer) { esp_ota_abort(handle); writer=false; }
    if (sha_live) { mbedtls_sha256_free(&sha); sha_live=false; }
    free(buffer); buffer=NULL;
    free(inflator); inflator=NULL;
    free(dictionary); dictionary=NULL;
    if (audio_paused) { i2s_audio_pause_for_ota(false); audio_paused=false; }
    _lock_acquire(&lock);
    phase=IDLE; owner=BLE_HS_CONN_HANDLE_NONE; fill=0;
    _lock_release(&lock);
}

static uint8_t begin_image(void)
{
    target=esp_ota_get_next_update_partition(NULL);
    if (!target || target == esp_ota_get_running_partition() || raw_size > target->size) return BEGIN_ERROR;
    buffer=heap_caps_malloc(window,MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) return NO_MEM;
    if (flags & COMPRESSED) {
        inflator=heap_caps_malloc(sizeof(*inflator),MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        dictionary=heap_caps_malloc(TINFL_LZ_DICT_SIZE,MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!inflator || !dictionary) return NO_MEM;
        tinfl_init(inflator);
    }
    dict_offset=0; inflate_done=false;
    mbedtls_sha256_init(&sha); sha_live=true;
    if (mbedtls_sha256_starts(&sha,0) != 0) return BEGIN_ERROR;
    if (interrupted()) return ABORTED;
    esp_err_t err=esp_ota_begin(target,(flags & SEQUENTIAL) ? OTA_WITH_SEQUENTIAL_WRITES : raw_size,&handle);
    if (err != ESP_OK) { ESP_LOGW(TAG,"OTA open: %s",esp_err_to_name(err)); return BEGIN_ERROR; }
    writer=true;
    return OTA_OK;
}

static uint8_t write_image(const uint8_t *p, size_t n)
{
    if (interrupted()) return ABORTED;
    if (n > raw_size - raw_done) return BAD_SIZE;
    if (mbedtls_sha256_update(&sha,p,n) || esp_ota_write(handle,p,n)!=ESP_OK) return BAD_WRITE;
    raw_done+=n;
    return OTA_OK;
}

static uint8_t flush_image(uint16_t len)
{
    if (!len) return OTA_OK;
    if (!(flags & COMPRESSED)) return write_image(buffer,len);
    if (inflate_done) return BAD_ZLIB;
    bool last = wire_done + len == wire_size;
    size_t at=0;
    for (;;) {
        if (interrupted()) return ABORTED;
        size_t in=len-at, out=TINFL_LZ_DICT_SIZE-dict_offset;
        tinfl_status rc=tinfl_decompress(inflator,buffer+at,&in,dictionary,
                          dictionary+dict_offset,&out,TINFL_FLAG_PARSE_ZLIB_HEADER |
                          (last ? 0 : TINFL_FLAG_HAS_MORE_INPUT));
        at+=in;
        if (out) {
            uint8_t st=write_image(dictionary+dict_offset,out);
            if (st!=OTA_OK) return st;
            dict_offset=(dict_offset+out) % TINFL_LZ_DICT_SIZE;
        }
        if (rc==TINFL_STATUS_DONE) {
            inflate_done=last && at==len;
            return inflate_done ? OTA_OK : BAD_ZLIB;
        }
        if (rc==TINFL_STATUS_NEEDS_MORE_INPUT && !last && at==len) return OTA_OK;
        if (rc<0 || (!in && !out) ||
            (rc!=TINFL_STATUS_HAS_MORE_OUTPUT && rc!=TINFL_STATUS_NEEDS_MORE_INPUT)) return BAD_ZLIB;
    }
}

static uint8_t verify_image(void)
{
    if (wire_done!=wire_size || raw_done!=raw_size) return BAD_SIZE;
    if ((flags & COMPRESSED) && !inflate_done) return BAD_ZLIB;
    uint8_t digest[32];
    if (mbedtls_sha256_finish(&sha,digest) || memcmp(digest,wanted_sha,sizeof(digest))) return BAD_SHA;
    esp_err_t err=esp_ota_end(handle);
    writer=false;
    if (err!=ESP_OK) return BAD_IMAGE;
    esp_app_desc_t app;
    if (esp_ota_get_partition_description(target,&app)!=ESP_OK ||
        strncmp(app.project_name,"EchoSync",sizeof(app.project_name))!=0) return WRONG_DEVICE;
    if (interrupted()) return ABORTED;
    i2s_audio_pause_for_ota(true); audio_paused=true;
    for (int i=0; i<75 && !i2s_audio_is_stopped_for_sleep(); ++i) {
        if (interrupted()) return ABORTED;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!i2s_audio_is_stopped_for_sleep()) return OTA_BUSY;
    if (!app_state_usb_present() || app_state_sleep_pending()) return ABORTED;
    _lock_acquire(&lock);
    bool stop=cancelled;
    if (!stop) phase=COMMIT;
    _lock_release(&lock);
    if (stop) return ABORTED;
    return esp_ota_set_boot_partition(target)==ESP_OK ? OTA_OK : BAD_BOOT;
}

// Local physical consent: press BOOT while already running, or use the USB serial console.
// No BLE or HTTP command can open the authorization window.
static void poll_arm(void)
{
    static unsigned pressed, serial_at;
    static const char command[]="ECHO-OTA-ARM\n";
    bool arm=false;
    if (gpio_get_level(GPIO_NUM_0)==0) {
        if (pressed<3 && ++pressed==3) arm=true;
    } else pressed=0;
    uint8_t bytes[64];
    int count=usb_console_ready ? usb_serial_jtag_read_bytes(bytes,sizeof(bytes),0) : 0;
    for (int i=0;i<count;i++) {
        if (bytes[i]==(uint8_t)command[serial_at]) {
            if (++serial_at==sizeof(command)-1) { arm=true; serial_at=0; }
        } else serial_at=bytes[i]=='E' ? 1 : 0;
    }
    if (!arm || !app_state_usb_present()) return;
    _lock_acquire(&lock);
    if (phase==IDLE && subscriber!=BLE_HS_CONN_HANDLE_NONE) {
        armed_conn=subscriber;
        armed_until=esp_timer_get_time()+60000000;
        ESP_LOGI(TAG,"BLE OTA armed for one attempt (60 seconds)");
    }
    _lock_release(&lock);
}

static void ota_task(void *unused)
{
    (void)unused;
    for (;;) {
        ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(100));
        poll_arm();
        bool usb=app_state_usb_present();
        _lock_acquire(&lock);
        if (!usb) armed_until=0;
        phase_t step=phase;
        uint16_t conn=owner, chunk=fill;
        bool synced=sync_ack, reply=abort_reply;
        int64_t now=esp_timer_get_time();
        bool stop=cancelled || !usb || now-activity>60000000 || now-started>900000000;
        _lock_release(&lock);
        if (step==IDLE) continue;
        if (stop) {
            if (reply) notify(conn,ACK,ABORTED,0,0);
            cleanup();
        } else if (step==BEGIN) {
            uint8_t st=begin_image();
            _lock_acquire(&lock);
            if (st==OTA_OK && !cancelled) { phase=RECEIVE; activity=esp_timer_get_time(); }
            else if (st==OTA_OK) st=ABORTED;
            _lock_release(&lock);
            if (st==OTA_OK && (flags & FAST_LINK)) {
                const struct ble_gap_upd_params params = {
                    .itvl_min=12,.itvl_max=24,.latency=0,.supervision_timeout=500,
                };
                (void)ble_gap_update_params(conn,&params);
            }
            notify(conn,READY,st,st==OTA_OK?window:0,(esp_timer_get_time()-now)/1000);
            if (st!=OTA_OK) cleanup();
        } else if (step==FLUSH) {
            uint8_t st=flush_image(chunk);
            if (st!=OTA_OK) { notify(conn,ACK,st,wire_done,raw_done); cleanup(); continue; }
            _lock_acquire(&lock);
            wire_done+=chunk; fill=0; drop_pending=false;
            synced=retry_ack || synced;
            retry_ack=false;
            phase=finish_queued?VERIFY:RECEIVE;
            finish_queued=false;
            activity=esp_timer_get_time();
            _lock_release(&lock);
            notify(conn,ACK,synced?RECOVERY:OTA_OK,wire_done,raw_done);
        } else if (step==VERIFY) {
            uint8_t st=verify_image();
            notify(conn,DONE,st,(esp_timer_get_time()-started)/1000,0);
            if (st==OTA_OK) {
                ESP_LOGI(TAG,"BLE OTA verified; rebooting into %s",target->label);
                vTaskDelay(pdMS_TO_TICKS(750));
                esp_restart();
            }
            cleanup();
        }
    }
}

static int ota_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr;
    bool control = arg != NULL;
    size_t len=OS_MBUF_PKTLEN(ctxt->om);
    uint8_t packet[MAX_PACKET];
    if (len==0 || len>(control?44:MAX_PACKET)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint16_t copied;
    if (ble_hs_mbuf_to_flat(ctxt->om,packet,sizeof(packet),&copied) || copied!=len) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (control && (packet[0]<START || packet[0]>LINK || len!=(packet[0]==START?44:1))) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (!control && len<=4) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint8_t response=0, status=OTA_OK;
    _lock_acquire(&lock);
    if (conn!=subscriber) {
        _lock_release(&lock);
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    int64_t now=esp_timer_get_time();
    if (control && packet[0]==START) {
        uint32_t raw=get32(packet+4), wire=get32(packet+8);
        uint8_t opts=packet[1];
        if (phase!=IDLE) status=OTA_BUSY;
        else if (!app_state_usb_present() || conn!=armed_conn || !armed_until || now>=armed_until) status=NOT_ARMED;
        else if ((opts & ~(COMPRESSED|SEQUENTIAL|FAST_LINK)) || raw<256 || raw>0x300000 ||
                 !wire || wire>0x300000 || (!(opts&COMPRESSED) && wire!=raw)) status=BAD_PARAM;
        else {
            armed_until=0;
            owner=conn;
            flags=opts; raw_size=raw; wire_size=wire;
            memcpy(wanted_sha,packet+12,sizeof(wanted_sha));
            uint16_t requested=get16(packet+2);
            window=requested<1024 ? 1024 : requested>WINDOW ? WINDOW : requested;
            wire_done=raw_done=fill=drops=0;
            cancelled=abort_reply=drop_pending=sync_ack=retry_ack=finish_queued=false;
            started=activity=now;
            phase=BEGIN;
        }
        if (status!=OTA_OK) response=READY;
    } else if (control && packet[0]==LINK) {
        response=LINK_INFO;
    } else if (conn!=owner || cancelled) {
        _lock_release(&lock);
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    } else if (control) {
        if (packet[0]==ABORT && phase!=COMMIT) {
            cancelled=abort_reply=true;
        } else if (packet[0]==SYNC && phase==RECEIVE) {
            sync_ack=true; phase=FLUSH; activity=now;
        } else if (packet[0]==SYNC && phase==FLUSH) {
            retry_ack=true;
        } else if (packet[0]==FINISH && phase==FLUSH) {
            finish_queued=true;
        } else if (packet[0]==FINISH && phase==RECEIVE && fill==0) {
            phase=VERIFY; activity=now;
        } else {
            _lock_release(&lock);
            return BLE_ATT_ERR_UNLIKELY;
        }
    } else if (phase==RECEIVE) {
        uint32_t available=wire_size-wire_done;
        if (available>window) available=window;
        if (!drop_pending && get32(packet)==wire_done+fill && len-4<=available-fill) {
            memcpy(buffer+fill,packet+4,len-4);
            fill+=len-4;
            activity=now;
            if (fill==available) { sync_ack=false; phase=FLUSH; }
        } else {
            drop_pending=true;
            if (drops<UINT16_MAX) ++drops;
        }
    }
    _lock_release(&lock);
    if (response) notify(conn,response,status,0,0);
    if (worker) xTaskNotifyGive(worker);
    return 0;
}

static const ble_uuid16_t service_uuid=BLE_UUID16_INIT(0x00ff);
static const ble_uuid16_t ctrl_uuid=BLE_UUID16_INIT(0xff05);
static const ble_uuid16_t data_uuid=BLE_UUID16_INIT(0xff06);
static const struct ble_gatt_chr_def ota_chars[] = {
    {.uuid=&ctrl_uuid.u,.access_cb=ota_access,.arg=(void *)1,.val_handle=&ctrl_handle,
     .flags=BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY},
    {.uuid=&data_uuid.u,.access_cb=ota_access,
     .flags=BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP},
    {0}
};
static const struct ble_gatt_svc_def ota_service[] = {
    {.type=BLE_GATT_SVC_TYPE_PRIMARY,.uuid=&service_uuid.u,.characteristics=ota_chars},
    {0}
};

void echo_ble_ota_subscribe(uint16_t conn, uint16_t attr, bool enabled)
{
    if (attr!=ctrl_handle) return;
    _lock_acquire(&lock);
    if (enabled) {
        if (subscriber==BLE_HS_CONN_HANDLE_NONE) subscriber=conn;
    } else if (subscriber==conn) {
        subscriber=BLE_HS_CONN_HANDLE_NONE;
        armed_until=0;
        if (owner==conn && phase!=COMMIT) cancelled=true;
    }
    _lock_release(&lock);
}

void echo_ble_ota_disconnect(uint16_t conn)
{
    _lock_acquire(&lock);
    if (subscriber==conn || conn==BLE_HS_CONN_HANDLE_NONE) {
        subscriber=BLE_HS_CONN_HANDLE_NONE;
        armed_until=0;
    }
    if ((owner==conn || conn==BLE_HS_CONN_HANDLE_NONE) && phase!=COMMIT) cancelled=true;
    _lock_release(&lock);
}

esp_err_t echo_ble_ota_init(void)
{
    if (!esp_ota_get_next_update_partition(NULL)) return ESP_OK;
    gpio_config_t input={.pin_bit_mask=1ULL<<GPIO_NUM_0,.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
    if (gpio_config(&input)!=ESP_OK) return ESP_FAIL;
    usb_serial_jtag_driver_config_t usb_cfg={.tx_buffer_size=128,.rx_buffer_size=128};
    usb_console_ready=usb_serial_jtag_driver_install(&usb_cfg)==ESP_OK;
    if (!usb_console_ready) ESP_LOGW(TAG,"USB OTA authorization unavailable; use BOOT");
    if (xTaskCreate(ota_task,"echo_ble_ota",4096,NULL,5,&worker)!=pdPASS) return ESP_ERR_NO_MEM;
    if (ble_gatts_count_cfg(ota_service)!=0 || ble_gatts_add_svcs(ota_service)!=0) return ESP_FAIL;
    return ESP_OK;
}
