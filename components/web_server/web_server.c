#include "web_server.h"

#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "app_state.h"
#include "ble_config.h"
#include "board_config.h"
#include "config_store.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "sd_card.h"
#include "status_led.h"
#include "webdav_client.h"
#include "wifi_manager.h"

static const char *TAG = "WebServer";

#if ECHO_FEATURE_WEB_SERVER
static const char *task_state_name(eTaskState state)
{
    switch (state) {
    case eRunning:
        return "running";
    case eReady:
        return "ready";
    case eBlocked:
        return "blocked";
    case eSuspended:
        return "suspended";
    case eDeleted:
        return "deleted";
    case eInvalid:
    default:
        return "invalid";
    }
}

static size_t known_task_stack_bytes(const char *task_name)
{
    if (!task_name) {
        return 0;
    }

    if (strcmp(task_name, "main") == 0) {
        return CONFIG_ESP_MAIN_TASK_STACK_SIZE;
    }
    if (strcmp(task_name, "IDLE0") == 0 || strcmp(task_name, "IDLE1") == 0) {
        return CONFIG_FREERTOS_IDLE_TASK_STACKSIZE;
    }
    if (strcmp(task_name, "Tmr Svc") == 0) {
        return CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH;
    }
    if (strcmp(task_name, "httpd") == 0) {
        return 8192;
    }
    if (strcmp(task_name, "status_led") == 0) {
        return 4096;
    }
    if (strcmp(task_name, "wifi_sntp") == 0) {
        return 4096;
    }
    if (strcmp(task_name, "wifi_manager") == 0) {
        return 6144;
    }
    if (strcmp(task_name, "webdav_ready") == 0 || strcmp(task_name, "webdav_auto") == 0 ||
        strcmp(task_name, "webdav_test") == 0) {
        return 7168;
    }
    if (strcmp(task_name, "i2s_audio") == 0) {
        return 8192;
    }
    if (strcmp(task_name, "usb_power") == 0) {
        return 2048;
    }
    if (strcmp(task_name, "sd_card") == 0 || strcmp(task_name, "file_state") == 0 ||
        strcmp(task_name, "rtc_pcf8563") == 0 || strcmp(task_name, "battery_adc") == 0) {
        return 4096;
    }
    if (strcmp(task_name, "ble_config") == 0) {
        return 6144;
    }

    return 0;
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    static const char page[] =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>EchoSync Debug</title>"
        "<style>"
        ":root{color-scheme:light}"
        "*{box-sizing:border-box}"
        "body{font-family:Arial,sans-serif;margin:0;background:#f3f6fb;color:#172033}"
        "main{max-width:1120px;margin:0 auto;padding:24px}"
        "header{display:flex;justify-content:space-between;align-items:flex-start;gap:16px;margin-bottom:18px}"
        "h1{font-size:30px;margin:4px 0 6px}"
        "h2{font-size:14px;margin:0 0 12px;color:#667085;font-weight:700;letter-spacing:0;text-transform:uppercase}"
        "a{color:#2563eb;text-decoration:none;font-size:14px}"
        ".eyebrow{font-size:12px;color:#667085;text-transform:uppercase}"
        ".summary{font-size:14px;color:#475467;line-height:1.5}"
        ".hero{display:grid;grid-template-columns:minmax(0,1.7fr) minmax(280px,.9fr);gap:12px;margin-bottom:18px}"
        ".panel{background:#fff;border:1px solid #d8dee9;border-radius:8px;padding:16px}"
        ".panel.tight{padding:14px}"
        ".hero-value{font-size:30px;font-weight:700;line-height:1.15;overflow-wrap:anywhere}"
        ".label{font-size:12px;color:#667085;margin-bottom:6px;text-transform:uppercase}"
        ".value{font-size:22px;font-weight:700;line-height:1.25;overflow-wrap:anywhere}"
        ".value.small{font-size:16px;font-weight:600}"
        ".sub{margin-top:8px;color:#667085;font-size:13px;line-height:1.5;overflow-wrap:anywhere}"
        ".hero-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin-top:14px}"
        ".mini{border-top:1px solid #e7ecf3;padding-top:10px}"
        ".mini-label{display:block;font-size:12px;color:#667085;margin-bottom:4px}"
        ".mini-value{display:block;font-size:14px;font-weight:600;line-height:1.4;overflow-wrap:anywhere}"
        ".meter{height:10px;background:#e8edf6;border-radius:999px;overflow:hidden;margin-top:14px}"
        ".meter span{display:block;height:100%;width:0;background:#2563eb}"
        ".section{margin-top:18px}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(240px,1fr));gap:12px}"
        ".list{display:grid;gap:8px}"
        ".row{display:flex;justify-content:space-between;gap:12px;font-size:13px;line-height:1.4}"
        ".row span:first-child{color:#667085}"
        ".row span:last-child{text-align:right;overflow-wrap:anywhere}"
        ".note{margin-top:18px;color:#667085;font-size:14px;line-height:1.5}"
        "@media (max-width:860px){main{padding:16px}.hero{grid-template-columns:1fr}.hero-grid{grid-template-columns:1fr}}"
        "</style></head><body><main>"
        "<header><div><div class=\"eyebrow\">EchoSync</div><h1>Debug Panel</h1><div class=\"summary\" id=\"summary\">Loading status...</div></div><div><a href=\"/settings\">Settings</a> | <a href=\"/tasks\">Tasks</a> | <a href=\"/files\">Files</a></div></header>"
        "<section class=\"hero\">"
        "<div class=\"panel\">"
        "<div class=\"eyebrow\">Recorder</div>"
        "<div class=\"hero-value\" id=\"recstate\">--</div>"
        "<div class=\"sub\" id=\"recsub\">--</div>"
        "<div class=\"meter\"><span id=\"slicefill\"></span></div>"
        "<div class=\"hero-grid\">"
        "<div class=\"mini\"><span class=\"mini-label\">Current file</span><span class=\"mini-value\" id=\"recfile\">--</span></div>"
        "<div class=\"mini\"><span class=\"mini-label\">Segment duration</span><span class=\"mini-value\" id=\"recduration\">--</span></div>"
        "<div class=\"mini\"><span class=\"mini-label\">Slice target</span><span class=\"mini-value\" id=\"recslice\">--</span></div>"
        "<div class=\"mini\"><span class=\"mini-label\">Last sync</span><span class=\"mini-value\" id=\"recsync\">--</span></div>"
        "</div></div>"
        "<div class=\"list\">"
        "<div class=\"panel tight\"><div class=\"label\">Alerts</div><div class=\"value small\" id=\"alerts\">--</div><div class=\"sub\" id=\"alertsdetail\">--</div></div>"
        "<div class=\"panel tight\"><div class=\"label\">Runtime</div><div class=\"value small\" id=\"uptime\">--</div><div class=\"sub\" id=\"runtime\">--</div></div>"
        "</div></section>"
        "<section class=\"section\"><h2>Time & Power</h2><div class=\"grid\">"
        "<div class=\"panel\"><div class=\"label\">RTC</div><div class=\"value\" id=\"rtc\">--</div><div class=\"sub\" id=\"rtcsub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Power</div><div class=\"value\" id=\"power\">--</div><div class=\"sub\" id=\"powersub\">--</div></div>"
        "</div></section>"
        "<section class=\"section\"><h2>Storage & Files</h2><div class=\"grid\">"
        "<div class=\"panel\"><div class=\"label\">SD Card</div><div class=\"value\" id=\"sd\">--</div><div class=\"sub\" id=\"sdsub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Files</div><div class=\"value\" id=\"files\">--</div><div class=\"sub\" id=\"filessub\">--</div></div>"
        "</div></section>"
        "<section class=\"section\"><h2>Audio Chain</h2><div class=\"grid\">"
        "<div class=\"panel\"><div class=\"label\">Capture</div><div class=\"value\" id=\"audio\">--</div><div class=\"sub\" id=\"audiosub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Levels</div><div class=\"value\" id=\"levels\">--</div><div class=\"sub\" id=\"levelsub\">--</div></div>"
        "</div></section>"
        "<section class=\"section\"><h2>Connectivity & System</h2><div class=\"grid\">"
        "<div class=\"panel\"><div class=\"label\">BLE</div><div class=\"value\" id=\"ble\">--</div><div class=\"sub\" id=\"blesub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">WiFi</div><div class=\"value\" id=\"wifi\">--</div><div class=\"sub\" id=\"wifisub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Module</div><div class=\"value\" id=\"module\">--</div><div class=\"sub\" id=\"modulesub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Memory</div><div class=\"value\" id=\"memory\">--</div><div class=\"sub\" id=\"memsub\">--</div></div>"
        "</div></section>"
        "<p class=\"note\" id=\"note\">Updating once per second.</p>"
        "</main><script>"
        "function setText(id,text){document.getElementById(id).textContent=text;}"
        "function psramText(d){return d.psram_initialized?(d.psram_size_mb+' MB'):('not initialized');}"
        "function gainText(d){return ((d.audio_gain_q8||256)/256).toFixed(1)+'x';}"
        "function agcText(d){const v=d.audio_agc_gain_q8;return v?(' AGC '+(v/256).toFixed(2)+'x'):'';}"
        "function levelText(v){return v+' ('+(((v||0)*100)/32768).toFixed(1)+'%)';}"
        "function durationSeconds(d){const bps=(d.audio_sample_rate_hz*d.audio_channels*d.audio_bits_per_sample)/8;return bps?(d.audio_recorded_bytes/bps):0;}"
        "function formatDuration(sec){sec=Math.max(0,Math.floor(sec));const h=Math.floor(sec/3600);const m=Math.floor((sec%3600)/60);const s=sec%60;if(h){return h+'h '+m+'m '+s+'s';}if(m){return m+'m '+s+'s';}return s+'s';}"
        "function formatMs(ms){return formatDuration((ms||0)/1000);}"
        "function syncText(d){return d.audio_last_sync_age_ms?('synced '+formatMs(d.audio_last_sync_age_ms)+' ago'):(d.audio_recording?'just started':'no recent sync');}"
        "function bleModeText(d){if(!d.ble_enabled){return 'disabled';}if(d.ble_connected){return 'connected';}if(d.ble_advertising){return 'advertising';}if(d.ble_ready){return d.usb_present?'idle':'usb-gated';}return 'not ready';}"
        "function wifiModeText(d){if(!d.wifi_enabled){return 'disabled';}if(!d.usb_present&&!d.wifi_ap_active){return 'usb-gated';}if(d.wifi_sta_connected){return 'sta connected';}if(d.wifi_sta_connecting){return 'connecting';}if(d.wifi_ap_active){return d.wifi_sta_configured?'softap + sta idle':'softap only';}return 'stopped';}"
        "function alertTexts(d){const out=[];if(d.battery_low){out.push('Battery: low voltage protection active');}if(d.sleep_pending){out.push('Sleep: '+(d.sleep_reason||'pending'));}if(d.audio_last_error){out.push('Audio: '+d.audio_last_error);}if(d.sd_inserted&&!d.sd_mounted&&d.sd_last_error){out.push('SD: '+d.sd_last_error);}if(!d.rtc_ready&&d.rtc_last_error){out.push('RTC: '+d.rtc_last_error);}if(d.ble_enabled&&d.usb_present&&d.ble_last_error){out.push('BLE: '+d.ble_last_error);}if(d.wifi_enabled&&d.usb_present&&d.wifi_last_error){out.push('WiFi: '+d.wifi_last_error);}if(d.file_last_error&&d.file_last_error.indexOf('failed')>=0){out.push('Files: '+d.file_last_error);}return out;}"
        "async function refresh(){"
        "try{"
        "const r=await fetch('/api/status',{cache:'no-store'});"
        "const d=await r.json();"
        "const alerts=alertTexts(d);"
        "const segmentSec=durationSeconds(d);"
        "const sliceRatio=d.audio_slice_seconds?Math.min(100,(segmentSec*100)/d.audio_slice_seconds):0;"
        "document.getElementById('slicefill').style.width=sliceRatio.toFixed(1)+'%';"
        "setText('summary',(d.audio_recording?'Recording':'Idle')+' | SD '+(d.sd_mounted?'mounted':'not ready')+' | RTC '+(d.rtc_source||'invalid')+' | BLE '+bleModeText(d)+' | WiFi '+wifiModeText(d)+' | uptime '+formatMs(d.uptime_ms));"
        "setText('alerts',alerts.length?alerts[0]:'No blocking alerts');"
        "setText('alertsdetail',alerts.length>1?alerts.slice(1).join(' | '):(d.file_last_error||'Watching RTC, storage, and audio chain.'));"
        "setText('uptime',formatMs(d.uptime_ms));"
        "setText('runtime','last sync '+syncText(d)+', heap '+d.heap_free_kb+' KB');"
        "setText('recstate',!d.audio_enabled?'Audio disabled':(!d.audio_ready?'Audio not ready':(d.audio_recording?'Recording':'Recorder idle')));"
        "setText('recsub',(d.audio_last_file||'no active file')+', '+(d.audio_recording?('segment '+formatDuration(segmentSec)):'waiting for next segment'));"
        "setText('recfile',d.audio_last_file||'no file yet');"
        "setText('recduration',formatDuration(segmentSec));"
        "setText('recslice',d.audio_slice_seconds+' s');"
        "setText('recsync',syncText(d));"
        "if(d.rtc_ready){setText('rtc',d.rtc_time+(d.rtc_valid?'':' (invalid)'));setText('rtcsub','source '+d.rtc_source+(d.rtc_last_error?(', '+d.rtc_last_error):''));}"
        "else{setText('rtc','not ready');setText('rtcsub',d.rtc_last_error||'waiting for RTC task');}"
        "setText('power',d.battery_low?'Low battery':(d.usb_present?'USB present':'Battery mode'));"
        "setText('powersub',(d.battery_valid?(d.battery_mv+' mV / '+(d.battery_mv/1000).toFixed(3)+' V'):'battery unavailable')+', '+(d.adc_valid?('ADC raw '+d.adc_raw+', '+d.adc_mv+' mV'):'ADC unavailable')+(d.sleep_pending?(', sleep '+(d.sleep_reason||'pending')):''));"
        "if(!d.sd_enabled){setText('sd','disabled');setText('sdsub','SD component disabled');}"
        "else if(!d.sd_inserted){setText('sd','not inserted');setText('sdsub','CD GPIO48 high');}"
        "else if(d.sd_mounted){setText('sd',(d.sd_card_name||'SD')+' '+d.sd_capacity_mb+' MB');setText('sdsub',d.sd_card_type+', '+d.sd_bus_width+'-bit, '+d.sd_real_freq_khz+' kHz, free '+d.sd_free_mb+' MB, test '+(d.sd_test_ok?'ok':'pending'));}"
        "else{setText('sd','inserted');setText('sdsub','mount failed: '+(d.sd_last_error||'waiting'));}"
        "setText('files',d.file_ready_count+' ready / '+d.file_partial_count+' partial');"
        "setText('filessub','total '+d.sd_recording_file_count+', current event '+(d.file_last_error||'none'));"
        "if(!d.audio_enabled){setText('audio','disabled');setText('audiosub','Audio capture disabled');}"
        "else if(!d.audio_ready){setText('audio','not ready');setText('audiosub',d.audio_last_error||'initializing');}"
        "else if(d.audio_recording){setText('audio','recording '+gainText(d)+agcText(d));setText('audiosub',d.audio_recorded_bytes+' bytes, slice '+d.audio_slice_seconds+' s, current file '+(d.audio_last_file||''));}"
        "else{setText('audio','idle '+gainText(d)+agcText(d));setText('audiosub',d.audio_sample_rate_hz+' Hz, '+d.audio_bits_per_sample+'-bit mono, next auto-start when SD is ready');}"
        "setText('levels','peak '+levelText(d.audio_peak_level));"
        "setText('levelsub','avg '+levelText(d.audio_average_level)+', clipped '+d.audio_clipped_samples+', sound '+(d.audio_sound_detected?'detected':'quiet')+(d.audio_last_error?(', last stop '+d.audio_last_error):''));"
        "setText('ble',bleModeText(d));"
        "setText('blesub',d.ble_enabled?('name '+(d.ble_device_name||'EchoSync')+(d.ble_last_error?(', '+d.ble_last_error):'')+(d.usb_present?'':', USB required for advertising')):'BLE config disabled');"
        "setText('wifi',wifiModeText(d));"
        "setText('wifisub',d.wifi_ap_active?('SoftAP '+(d.wifi_sta_connected?('up, STA '+(d.wifi_sta_ssid||'')+' @ '+(d.wifi_sta_ip||'no ip')+(d.wifi_sntp_syncing?', SNTP syncing':(d.wifi_time_synced?', RTC synced':(d.wifi_last_error?(', '+d.wifi_last_error):', awaiting SNTP')))):(d.wifi_sta_configured?('up, target '+(d.wifi_sta_ssid||'')+(d.wifi_last_error?(', '+d.wifi_last_error):(d.wifi_sntp_syncing?', syncing time':''))):'up, waiting for BLE/web credentials'))):(d.usb_present?'WiFi runtime starting':'USB absent, radios stopped'));"
        "setText('module',d.chip_model+' rev '+d.chip_revision);"
        "setText('modulesub',d.chip_cores+' cores, flash '+d.flash_size_mb+' MB, PSRAM '+psramText(d)+', CPU '+(d.cpu_freq_mhz||'?')+' MHz');"
        "setText('memory',d.heap_free_kb+' KB free');"
        "setText('memsub','largest '+d.heap_largest_free_kb+' KB, internal '+d.internal_heap_free_kb+' KB, PSRAM heap '+d.psram_heap_free_kb+' KB');"
        "setText('note',d.audio_recording?'Recorder is actively writing, syncing, and rotating segments.':(d.file_last_error?('Last file event: '+d.file_last_error):(d.usb_present?'USB is present: battery terminal voltage can move while TC4056 is charging.':'Updating once per second.')));"
        "}catch(e){setText('note','Update failed: '+e);}"
        "}"
        "setInterval(refresh,1000);refresh();"
        "</script></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t tasks_get_handler(httpd_req_t *req)
{
    static const char page[] =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>EchoSync Task Memory</title>"
        "<style>"
        "body{font-family:Arial,sans-serif;margin:0;background:#f3f6fb;color:#172033}"
        "main{max-width:1180px;margin:0 auto;padding:20px}"
        "header{display:flex;justify-content:space-between;align-items:flex-start;gap:16px;margin-bottom:16px}"
        "h1{margin:4px 0 6px;font-size:28px}"
        "a{color:#2563eb;text-decoration:none;font-size:14px}"
        ".eyebrow{font-size:12px;color:#667085;text-transform:uppercase}"
        ".summary{font-size:14px;color:#475467;line-height:1.5}"
        ".panel{background:#fff;border:1px solid #d8dee9;border-radius:8px;padding:14px;margin-bottom:14px}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:12px}"
        ".label{font-size:12px;color:#667085;text-transform:uppercase;margin-bottom:6px}"
        ".value{font-size:22px;font-weight:700}"
        ".sub{font-size:13px;color:#667085;line-height:1.45;margin-top:6px}"
        "table{width:100%;border-collapse:collapse;background:#fff;border:1px solid #d8dee9;border-radius:8px;overflow:hidden}"
        "th,td{padding:10px 12px;border-bottom:1px solid #e5e7eb;font-size:13px;text-align:left;vertical-align:top}"
        "th{background:#f8fafc;color:#667085;text-transform:uppercase;font-size:12px}"
        "tr:last-child td{border-bottom:none}"
        ".mono{font-family:Consolas,monospace}"
        ".note{font-size:13px;color:#667085;line-height:1.5;margin-top:12px}"
        "@media (max-width:900px){main{padding:14px}table{display:block;overflow:auto;white-space:nowrap}}"
        "</style></head><body><main>"
        "<header><div><div class=\"eyebrow\">EchoSync</div><h1>Task Memory</h1><div class=\"summary\">This page is for stack sizing and heap debugging. Remaining and peak-used stack values are based on the FreeRTOS high-water mark, so they represent historical minimum free stack rather than an exact instantaneous snapshot.</div></div><div><a href=\"/\">Debug Panel</a> | <a href=\"/settings\">Settings</a> | <a href=\"/files\">Files</a></div></header>"
        "<div class=\"grid\">"
        "<div class=\"panel\"><div class=\"label\">Heap Free</div><div class=\"value\" id=\"heapFree\">--</div><div class=\"sub\" id=\"heapFreeSub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Largest Block</div><div class=\"value\" id=\"heapLargest\">--</div><div class=\"sub\" id=\"heapLargestSub\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Task Count</div><div class=\"value\" id=\"taskCount\">--</div><div class=\"sub\" id=\"taskCountSub\">--</div></div>"
        "</div>"
        "<table><thead><tr><th>Task</th><th>State</th><th>Prio</th><th>Configured</th><th>Min Free</th><th>Peak Used</th><th>Task #</th></tr></thead><tbody id=\"rows\"><tr><td colspan=\"7\">Loading…</td></tr></tbody></table>"
        "<div class=\"note\" id=\"note\">Refreshing every 2 seconds.</div>"
        "<script>"
        "function fmtBytes(v){if(v===null||v===undefined||v===''){return '-';}return v+' B';}"
        "function setText(id,text){document.getElementById(id).textContent=text;}"
        "function render(data){setText('heapFree',fmtBytes(data.heap_free_bytes));setText('heapFreeSub','internal '+fmtBytes(data.internal_heap_free_bytes)+', psram '+fmtBytes(data.psram_heap_free_bytes));setText('heapLargest',fmtBytes(data.heap_largest_free_bytes));setText('heapLargestSub','largest contiguous allocatable block');setText('taskCount',String(data.task_count||0));setText('taskCountSub',(data.trace_enabled?'trace on':'trace off')+', watermark values are historical minimum free stack');const rows=(data.tasks||[]).map(t=>'<tr><td class=\"mono\">'+t.name+'</td><td>'+t.state+'</td><td>'+t.priority+'</td><td>'+(t.configured_stack_known?fmtBytes(t.configured_stack_bytes):'-')+'</td><td>'+fmtBytes(t.min_free_stack_bytes)+'</td><td>'+(t.configured_stack_known?fmtBytes(t.peak_used_stack_bytes):'-')+'</td><td>'+t.task_number+'</td></tr>').join('');document.getElementById('rows').innerHTML=rows||'<tr><td colspan=\"7\">No tasks reported</td></tr>';setText('note','Refreshing every 2 seconds. Use Configured / Min Free / Peak Used to right-size stacks.');}"
        "async function refresh(){try{const r=await fetch('/api/tasks',{cache:'no-store'});const d=await r.json();render(d);}catch(e){setText('note','Task refresh failed: '+e);}}"
        "setInterval(refresh,2000);refresh();"
        "</script></main></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t settings_get_handler(httpd_req_t *req)
{
    static const char page[] =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>EchoSync Settings</title>"
        "<style>"
        ":root{color-scheme:light}"
        "*{box-sizing:border-box}"
        "body{font-family:Arial,sans-serif;margin:0;background:#f3f6fb;color:#172033}"
        "main{max-width:1040px;margin:0 auto;padding:24px}"
        "header{display:flex;justify-content:space-between;align-items:flex-start;gap:16px;margin-bottom:18px}"
        "h1{font-size:30px;margin:4px 0 6px}"
        "h2{font-size:14px;margin:0 0 12px;color:#667085;font-weight:700;text-transform:uppercase}"
        "a{color:#2563eb;text-decoration:none;font-size:14px}"
        ".eyebrow{font-size:12px;color:#667085;text-transform:uppercase}"
        ".summary{font-size:14px;color:#475467;line-height:1.5;max-width:760px}"
        ".section{margin-top:18px}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:12px}"
        ".panel{background:#fff;border:1px solid #d8dee9;border-radius:8px;padding:16px}"
        ".label{display:block;font-size:12px;color:#667085;margin-bottom:8px;text-transform:uppercase}"
        "input,select,button{font:inherit;border:1px solid #cfd6e3;border-radius:6px;background:#fff;padding:10px 12px}"
        "input[type=number]{width:100%}"
        "input[type=text]{width:100%}"
        "input[type=password]{width:100%}"
        "button{background:#172033;color:#fff;border-color:#172033;cursor:pointer}"
        ".actions{display:flex;align-items:center;gap:12px;flex-wrap:wrap;margin-top:14px}"
        ".hint{margin-top:8px;color:#667085;font-size:13px;line-height:1.45}"
        ".status{font-size:14px;color:#475467;line-height:1.5}"
        ".row{display:flex;justify-content:space-between;gap:12px;font-size:13px;line-height:1.45}"
        ".row span:first-child{color:#667085}"
        ".row span:last-child{text-align:right;overflow-wrap:anywhere}"
        ".stack{display:grid;gap:10px}"
        ".checkbox{display:flex;align-items:center;gap:10px;font-size:14px}"
        ".checkbox input{width:18px;height:18px;padding:0}"
        ".chip{display:inline-block;padding:3px 8px;border:1px solid #cfd6e3;border-radius:999px;font-size:12px;color:#475467;background:#f8fafc;margin-right:8px;margin-top:6px}"
        "@media (max-width:860px){main{padding:16px}}"
        "</style></head><body><main>"
        "<header><div><div class=\"eyebrow\">EchoSync</div><h1>Settings</h1><div class=\"summary\">Configuration is stored in NVS. Use this page to define how the recorder behaves and where it should send data once networking is available.</div></div><div><a href=\"/\">Debug Panel</a> | <a href=\"/tasks\">Tasks</a> | <a href=\"/files\">Files</a></div></header>"
        "<section class=\"section\"><h2>Core Settings</h2><div class=\"grid\">"
        "<div class=\"panel\">"
        "<label class=\"label\" for=\"deviceName\">Device Name</label>"
        "<input id=\"deviceName\" type=\"text\" maxlength=\"32\" placeholder=\"EchoSync-S3\">"
        "<div class=\"hint\">Allowed characters: letters, numbers, dot, underscore, and hyphen.</div>"
        "</div>"
        "<div class=\"panel\">"
        "<label class=\"label\" for=\"gain\">Recording Gain</label>"
        "<select id=\"gain\">"
        "<option value=\"256\">1x</option>"
        "<option value=\"512\">2x</option>"
        "<option value=\"1024\">4x</option>"
        "<option value=\"1536\">6x</option>"
        "<option value=\"2048\">8x</option>"
        "</select>"
        "<div class=\"hint\">Matches the existing software gain ladder used by the capture pipeline.</div>"
        "</div>"
        "<div class=\"panel\">"
        "<label class=\"label\">AGC</label>"
        "<label class=\"checkbox\"><input id=\"agcEnabled\" type=\"checkbox\"><span>Enable automatic gain control</span></label>"
        "<label class=\"label\" for=\"agcTarget\" style=\"margin-top:12px\">AGC Target Level</label>"
        "<select id=\"agcTarget\">"
        "<option value=\"16384\">Quiet (high gain)</option>"
        "<option value=\"8192\">Normal</option>"
        "<option value=\"4096\">Loud (low gain)</option>"
        "</select>"
        "<div class=\"hint\">AGC adjusts gain dynamically. Quiet mode amplifies more for soft sounds; Loud mode limits gain for strong signals.</div>"
        "</div>"
        "<div class=\"panel\">"
        "<label class=\"label\" for=\"sliceSeconds\">Slice Duration (seconds)</label>"
        "<input id=\"sliceSeconds\" type=\"number\" min=\"60\" max=\"86400\" step=\"60\">"
        "<div class=\"hint\">Valid range: 60 to 86400 seconds. Segment rotation uses this target for `.part -> .wav` rollover.</div>"
        "</div>"
        "<div class=\"panel\">"
        "<label class=\"label\">Indicators</label>"
        "<label class=\"checkbox\"><input id=\"ledEnabled\" type=\"checkbox\"><span>Status LED enabled</span></label>"
        "<div class=\"hint\">Turning this off keeps the board LED dark even during recording.</div>"
        "</div>"
        "</div>"
        "<div class=\"actions\"><button onclick=\"saveCore()\">Save Core Settings</button><div class=\"status\" id=\"coreState\">Loading settings...</div></div>"
        "</section>"
        "<section class=\"section\"><h2>WiFi Station</h2><div class=\"grid\">"
        "<div class=\"panel\">"
        "<label class=\"label\" for=\"wifiSsid\">Station SSID</label>"
        "<input id=\"wifiSsid\" type=\"text\" maxlength=\"32\" placeholder=\"Your access point\">"
        "<label class=\"label\" for=\"wifiPassword\" style=\"margin-top:14px\">Station Password</label>"
        "<input id=\"wifiPassword\" type=\"password\" maxlength=\"64\" placeholder=\"Leave blank to keep current password\">"
        "<label class=\"checkbox\" style=\"margin-top:12px\"><input id=\"clearWifiPassword\" type=\"checkbox\"><span>Save empty password / clear the stored password</span></label>"
        "<div class=\"hint\">SSID is readable here. The password stays write-only: leave it blank to keep the current value, or tick the checkbox to clear it.</div>"
        "</div>"
        "<div class=\"panel stack\">"
        "<div class=\"row\"><span>Stored SSID</span><span id=\"wifiStoredState\">--</span></div>"
        "<div class=\"row\"><span>Password State</span><span id=\"wifiPasswordState\">--</span></div>"
        "<div class=\"row\"><span>Runtime</span><span id=\"wifiRuntimeState\">--</span></div>"
        "<div class=\"row\"><span>Signal</span><span id=\"wifiSignalState\">--</span></div>"
        "<div class=\"hint\">Saving here writes NVS and asks the WiFi manager to reload immediately. SoftAP stays available for local debugging.</div>"
        "</div>"
        "</div>"
        "<div class=\"actions\"><button onclick=\"saveWifi()\">Save WiFi Settings</button><div class=\"status\" id=\"wifiSaveState\">Load current WiFi configuration first.</div></div>"
        "</section>"
        "<section class=\"section\"><h2>WebDAV Upload</h2><div class=\"grid\">"
        "<div class=\"panel\">"
        "<label class=\"label\" for=\"webdavUrl\">Server URL</label>"
        "<input id=\"webdavUrl\" type=\"text\" maxlength=\"255\" placeholder=\"https://example.com/remote.php/dav/files/user\">"
        "<label class=\"label\" for=\"webdavUsername\" style=\"margin-top:14px\">Username</label>"
        "<input id=\"webdavUsername\" type=\"text\" maxlength=\"64\" placeholder=\"WebDAV account\">"
        "<label class=\"label\" for=\"webdavPassword\" style=\"margin-top:14px\">App Password</label>"
        "<input id=\"webdavPassword\" type=\"password\" maxlength=\"64\" placeholder=\"Leave blank to keep current password\">"
        "<label class=\"label\" for=\"uploadDir\" style=\"margin-top:14px\">Upload Directory</label>"
        "<input id=\"uploadDir\" type=\"text\" maxlength=\"127\" placeholder=\"/EchoSync\">"
        "<label class=\"checkbox\" style=\"margin-top:12px\"><input id=\"clearWebdavPassword\" type=\"checkbox\"><span>Clear the stored WebDAV password</span></label>"
        "<div class=\"hint\">URL must start with http:// or https://. Upload directory must start with /; the test client will try to create missing folders before uploading.</div>"
        "</div>"
        "<div class=\"panel stack\">"
        "<div class=\"row\"><span>Stored Endpoint</span><span id=\"davStoredState\">--</span></div>"
        "<div class=\"row\"><span>Password State</span><span id=\"davPasswordState\">--</span></div>"
        "<div class=\"row\"><span>Last Target</span><span id=\"davTargetState\">--</span></div>"
        "<div class=\"row\"><span>Test Upload</span><span id=\"uploadTestState\">--</span></div>"
        "<div class=\"row\"><span>Ready WAV Upload</span><span id=\"readyUploadState\">--</span></div>"
        "<div class=\"row\"><span>Last Completed Size</span><span id=\"uploadBytesState\">--</span></div>"
        "<div class=\"row\"><span>Last Completed Time</span><span id=\"uploadDurationState\">--</span></div>"
        "<div class=\"row\"><span>Last SD Lock Wait</span><span id=\"uploadSdWaitState\">--</span></div>"
        "<div class=\"row\"><span>Last Connect or TLS</span><span id=\"uploadConnectState\">--</span></div>"
        "<div class=\"row\"><span>Last Body Send Time</span><span id=\"uploadSendState\">--</span></div>"
        "<div class=\"row\"><span>Last Response Wait</span><span id=\"uploadResponseState\">--</span></div>"
        "<div class=\"row\"><span>Last Average Throughput</span><span id=\"uploadRateState\">--</span></div>"
        "<div class=\"row\"><span>Write Calls</span><span id=\"uploadWriteCallsState\">--</span></div>"
        "<div class=\"row\"><span>Average Write Time</span><span id=\"uploadAvgWriteState\">--</span></div>"
        "<div class=\"row\"><span>Max Write Time</span><span id=\"uploadMaxWriteState\">--</span></div>"
        "<div class=\"row\"><span>Slow Writes</span><span id=\"uploadSlowWritesState\">--</span></div>"
        "<div class=\"row\"><span>Auto Upload</span><span id=\"autoUploadState\">--</span></div>"
        "<div class=\"row\"><span>Delete Result</span><span id=\"deleteState\">--</span></div>"
        "<div class=\"hint\">The test upload writes a small <code>success_connection.txt</code> file to the configured directory. Passwords stay write-only here.</div>"
        "</div>"
        "</div>"
        "<div class=\"actions\"><button onclick=\"saveWebdav()\">Save WebDAV Settings</button><button onclick=\"testUpload()\">Run Test Upload</button><button onclick=\"uploadReadyFile()\">Upload One READY WAV</button><div class=\"status\" id=\"webdavSaveState\">WebDAV settings are not configured yet.</div></div>"
        "</section>"
        "<section class=\"section\"><h2>Runtime Notes</h2><div class=\"grid\">"
        "<div class=\"panel\"><div class=\"label\">Recorder</div><div class=\"status\" id=\"runtimeState\">--</div></div>"
        "<div class=\"panel\"><div class=\"label\">Time Strategy</div><div class=\"status\" id=\"timeState\">--</div></div>"
        "</div></section>"
        "<section class=\"section\"><h2>Connectivity</h2><div class=\"grid\">"
        "<div class=\"panel\"><div class=\"label\">BLE GATT</div><div class=\"status\" id=\"bleState\">--</div><div class=\"hint\">USB present starts advertising. Today BLE is best used as a maintenance path for device name, time, gain, slice, LED, and WiFi credentials. WebDAV can continue to live on the web settings page for now.</div></div>"
        "<div class=\"panel\"><div class=\"label\">WiFi</div><div class=\"status\" id=\"wifiState\">--</div><div class=\"hint\">Edit SSID here or via BLE. Runtime status below tracks SoftAP, STA, and SNTP.</div></div>"
        "<div class=\"panel\"><div class=\"label\">WebDAV Upload</div><div class=\"status\" id=\"davState\">--</div><div class=\"hint\">This path now owns the server URL, username, app password, upload directory, and the one-shot connectivity check.</div></div>"
        "</div></section>"
        "<section class=\"section\"><h2>Scope</h2><div class=\"panel stack\">"
        "<div class=\"row\"><span>Debug SoftAP</span><span id=\"softapState\">--</span></div>"
        "<div class=\"row\"><span>Upload Directory</span><span id=\"uploadState\">--</span></div>"
        "<div class=\"row\"><span>Current Focus</span><span>WebDAV config, connectivity check, then upload queue wiring</span></div>"
        "<div><span class=\"chip\">NVS-backed</span><span class=\"chip\">No password echo</span><span class=\"chip\">Test upload ready</span></div>"
        "</div></section>"
        "</main><script>"
        "function setText(id,text){document.getElementById(id).textContent=text;}"
        "function formatBytes(v){v=Number(v||0);if(!v){return '--';}if(v>=1024*1024){return (v/1048576).toFixed(2)+' MB';}if(v>=1024){return (v/1024).toFixed(1)+' KB';}return v+' B';}"
        "function formatDurationMs(v){v=Number(v||0);if(!v){return '--';}if(v>=10000){return (v/1000).toFixed(0)+' s';}if(v>=1000){return (v/1000).toFixed(1)+' s';}return v+' ms';}"
        "function formatRate(v){v=Number(v||0);if(!v){return '--';}if(v>=1024*1024){return (v/1048576).toFixed(2)+' MB/s';}if(v>=1024){return (v/1024).toFixed(1)+' KB/s';}return v+' B/s';}"
        "function wifiSignalText(s){if(!s.wifi_sta_connected){return s.wifi_sta_configured?'awaiting connection':'not available';}if(!s.wifi_ap_info_valid){return 'sampling';}return s.wifi_rssi_dbm+' dBm on channel '+s.wifi_channel;}"
        "function gainText(v){return (v/256).toFixed(1)+'x';}"
        "function sliceText(v){v=Number(v||0);if(v>=3600){return (v/3600).toFixed(v%3600?1:0)+' h';}if(v>=60){return (v/60).toFixed(v%60?1:0)+' min';}return v+' s';}"
        "function yesNo(v){return v?'configured':'not configured';}"
        "function bleSummary(s){if(!s.ble_enabled){return 'BLE config is disabled.';}const mode=s.ble_connected?'connected':(s.ble_advertising?'advertising':(s.ble_ready?(s.usb_present?'idle and waiting for a client':'ready but gated until USB is present'):'initializing'));return 'State '+mode+', name '+(s.ble_device_name||'EchoSync')+(s.ble_last_error?(', last error '+s.ble_last_error):'.');}"
        "function wifiSummary(s,cfg){if(!s.wifi_enabled){return 'WiFi manager is disabled.';}if(!s.usb_present&&!s.wifi_ap_active){return 'USB absent: WiFi runtime is stopped.';}if(s.wifi_sta_connected){const sync=s.wifi_sntp_syncing?'SNTP syncing':(s.wifi_time_synced?'RTC synced from SNTP':(s.wifi_last_error||'awaiting SNTP'));const signal=s.wifi_ap_info_valid?(' RSSI '+s.wifi_rssi_dbm+' dBm on channel '+s.wifi_channel+'.'):' Signal sampling pending.';return 'STA connected to '+(s.wifi_sta_ssid||'')+' with IP '+(s.wifi_sta_ip||'pending')+'; '+sync+'.'+signal;}if(s.wifi_sta_connecting){return 'Trying STA connection to '+(s.wifi_sta_ssid||'')+(s.wifi_last_error?(' ('+s.wifi_last_error+')'):'')+(s.wifi_ap_active?'. SoftAP remains available at 192.168.4.1.':'. SoftAP is currently disabled.');}if(s.wifi_ap_active&&s.wifi_sta_configured){return 'SoftAP is up and STA credentials are stored for '+(s.wifi_sta_ssid||'')+(s.wifi_last_error?(', '+s.wifi_last_error):'.');}if(s.wifi_ap_active){return 'SoftAP is up at 192.168.4.1. No STA credentials saved yet; use this page or BLE to write them.';}return cfg.wifi_ssid_present||cfg.wifi_password_present?'Credentials are stored and will be applied when USB is present.':'No STA credentials saved yet.';}"
        "function uploadSummary(s){if(s.webdav_test_running){return 'running';}if(s.webdav_last_http_code){return 'HTTP '+s.webdav_last_http_code+(s.webdav_last_error?(' ('+s.webdav_last_error+')'):'');}if(s.webdav_last_error){return s.webdav_last_error;}return s.webdav_last_result||'idle';}"
        "function davSummary(cfg,s){if(cfg.webdav_url_present){let parts=['URL '+yesNo(cfg.webdav_url_present),'user '+yesNo(cfg.webdav_username_present),'password '+yesNo(cfg.webdav_password_present)];let auto=s.webdav_auto_enabled?(s.webdav_auto_running?' Auto upload running.':' Auto upload idle.'):'';return 'Stored '+parts.join(', ')+'. '+(s.webdav_test_running?'Test upload is running.':(s.webdav_last_result?('Last result: '+s.webdav_last_result+'.'):'No test result yet.'))+auto;}return 'No WebDAV endpoint configured yet.';}"
        "function renderSettings(cfg,status,hydrateInputs){"
        "if(hydrateInputs){"
        "document.getElementById('deviceName').value=cfg.device_name||'EchoSync';"
        "document.getElementById('gain').value=String(cfg.audio_gain_q8||1024);"
        "document.getElementById('sliceSeconds').value=String(cfg.record_slice_seconds||300);"
        "document.getElementById('agcEnabled').checked=!!cfg.agc_enabled;"
        "document.getElementById('agcTarget').value=String(cfg.agc_target_q8||8192);"
        "document.getElementById('ledEnabled').checked=!!cfg.led_enabled;"
        "document.getElementById('wifiSsid').value=cfg.wifi_ssid||'';"
        "document.getElementById('wifiPassword').value='';"
        "document.getElementById('clearWifiPassword').checked=false;"
        "document.getElementById('webdavUrl').value=cfg.webdav_url||'';"
        "document.getElementById('webdavUsername').value=cfg.webdav_username||'';"
        "document.getElementById('webdavPassword').value='';"
        "document.getElementById('uploadDir').value=cfg.upload_dir||'/';"
        "document.getElementById('clearWebdavPassword').checked=false;"
        "}"
        "setText('coreState','Current '+(cfg.device_name||'EchoSync')+' | gain '+gainText(cfg.audio_gain_q8||1024)+' | slice '+sliceText(cfg.record_slice_seconds||300)+' | LED '+(cfg.led_enabled?'on':'off'));"
        "setText('wifiStoredState',cfg.wifi_ssid_present?(cfg.wifi_ssid||'stored'):'not configured');"
        "setText('wifiPasswordState',cfg.wifi_password_present?'stored in NVS':'empty / open network');"
        "setText('wifiRuntimeState',wifiSummary(status,cfg));"
        "setText('wifiSignalState',wifiSignalText(status));"
        "setText('wifiSaveState',cfg.wifi_ssid_present?('Editing '+(cfg.wifi_ssid||'stored SSID')+'. Password is write-only.'):'No SSID saved yet. Add one here or over BLE.');"
        "setText('davStoredState',cfg.webdav_url_present?(cfg.webdav_url||'stored endpoint'):'not configured');"
        "setText('davPasswordState',cfg.webdav_password_present?'stored in NVS':'empty');"
        "setText('davTargetState',status.webdav_last_target||'not run yet');"
        "setText('uploadTestState',uploadSummary(status));"
        "setText('readyUploadState',status.webdav_last_result||'idle');"
        "setText('uploadBytesState',formatBytes(status.webdav_last_upload_bytes));"
        "setText('uploadDurationState',formatDurationMs(status.webdav_last_upload_duration_ms));"
        "setText('uploadSdWaitState',formatDurationMs(status.webdav_last_upload_sd_lock_wait_ms));"
        "setText('uploadConnectState',formatDurationMs(status.webdav_last_upload_connect_ms));"
        "setText('uploadSendState',formatDurationMs(status.webdav_last_upload_send_ms));"
        "setText('uploadResponseState',formatDurationMs(status.webdav_last_upload_response_ms));"
        "setText('uploadRateState',formatRate(status.webdav_last_upload_rate_bps));"
        "setText('uploadWriteCallsState',String(status.webdav_last_upload_write_calls||0));"
        "setText('uploadAvgWriteState',formatDurationMs(status.webdav_last_upload_avg_write_ms));"
        "setText('uploadMaxWriteState',formatDurationMs(status.webdav_last_upload_max_write_ms));"
        "setText('uploadSlowWritesState',String(status.webdav_last_upload_slow_writes||0));"
        "setText('autoUploadState',status.webdav_auto_enabled?((status.webdav_auto_running?'running':'idle')+(status.webdav_auto_last_result?(' | '+status.webdav_auto_last_result):'')+(status.webdav_auto_last_error?(' ('+status.webdav_auto_last_error+')'):'')):'disabled');"
        "setText('deleteState',status.webdav_last_delete_result?(status.webdav_last_delete_result+(status.webdav_last_delete_error?(' ('+status.webdav_last_delete_error+')'):'')):'idle');"
        "setText('webdavSaveState',cfg.webdav_url_present?('Endpoint '+(cfg.webdav_url||'configured')+', user '+(cfg.webdav_username||'not set')+', dir '+(cfg.upload_dir||'/')+'.'):'No WebDAV endpoint configured yet.');"
        "setText('runtimeState',status.audio_recording?('Recording '+(status.audio_last_file||'active segment')+', sync '+(status.audio_last_sync_age_ms?Math.floor(status.audio_last_sync_age_ms/1000)+' s ago':'just started')):('Idle, gain '+gainText(status.audio_gain_q8||1024)+', next auto-start when SD is ready.'));"
        "setText('timeState',status.rtc_source==='compile'?'Boot writes compile time into RTC, then the RTC keeps running locally.':'Current source: '+(status.rtc_source||'invalid')+'.');"
        "setText('bleState',bleSummary(status));"
        "setText('wifiState',wifiSummary(status,cfg));"
        "setText('davState',davSummary(cfg,status));"
        "setText('softapState',(cfg.softap_ssid||'EchoSync')+' at '+(cfg.softap_ip||'192.168.4.1'));"
        "setText('uploadState',cfg.upload_dir||'/');"
        "}"
        "async function refreshState(hydrateInputs){"
        "const [cfgResp,statusResp]=await Promise.all([fetch('/api/settings',{cache:'no-store'}),fetch('/api/status',{cache:'no-store'})]);"
        "const cfg=await cfgResp.json();"
        "const status=await statusResp.json();"
        "renderSettings(cfg,status,hydrateInputs);"
        "}"
        "async function saveCore(){"
        "const params=new URLSearchParams({"
        "device_name:document.getElementById('deviceName').value.trim(),"
        "audio_gain_q8:document.getElementById('gain').value,"
        "agc_enabled:document.getElementById('agcEnabled').checked?'1':'0',"
        "agc_target_q8:document.getElementById('agcTarget').value,"
        "record_slice_seconds:document.getElementById('sliceSeconds').value,"
        "led_enabled:document.getElementById('ledEnabled').checked?'1':'0'"
        "});"
        "const r=await fetch('/api/settings/core?'+params.toString(),{method:'POST'});"
        "if(!r.ok){setText('coreState','Save failed: '+await r.text());return;}"
        "const d=await r.json();"
        "setText('coreState','Saved '+d.device_name+' | gain '+gainText(d.audio_gain_q8)+' | slice '+sliceText(d.record_slice_seconds)+' | LED '+(d.led_enabled?'on':'off'));"
        "}"
        "async function saveWifi(){"
        "const params=new URLSearchParams({wifi_ssid:document.getElementById('wifiSsid').value.trim(),clear_wifi_password:document.getElementById('clearWifiPassword').checked?'1':'0'});"
        "const password=document.getElementById('wifiPassword').value;"
        "if(password.length){params.set('wifi_password',password);}"
        "const r=await fetch('/api/settings/wifi',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:params.toString()});"
        "if(!r.ok){setText('wifiSaveState','Save failed: '+await r.text());return;}"
        "const d=await r.json();"
        "document.getElementById('wifiPassword').value='';"
        "document.getElementById('clearWifiPassword').checked=false;"
        "await refreshState(true);"
        "setText('wifiSaveState','Saved SSID '+(d.wifi_ssid||'<cleared>')+', password '+(d.wifi_password_present?'stored':'empty')+'. WiFi reload requested.');"
        "}"
        "async function saveWebdav(){"
        "const params=new URLSearchParams({"
        "webdav_url:document.getElementById('webdavUrl').value.trim(),"
        "webdav_username:document.getElementById('webdavUsername').value.trim(),"
        "upload_dir:(document.getElementById('uploadDir').value.trim()||'/'),"
        "clear_webdav_password:document.getElementById('clearWebdavPassword').checked?'1':'0'"
        "});"
        "const password=document.getElementById('webdavPassword').value;"
        "if(password.length){params.set('webdav_password',password);}"
        "const r=await fetch('/api/settings/webdav',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:params.toString()});"
        "if(!r.ok){setText('webdavSaveState','Save failed: '+await r.text());return;}"
        "const d=await r.json();"
        "document.getElementById('webdavPassword').value='';"
        "document.getElementById('clearWebdavPassword').checked=false;"
        "await refreshState(true);"
        "setText('webdavSaveState','Saved WebDAV endpoint '+(d.webdav_url||'<cleared>')+', user '+(d.webdav_username||'<empty>')+', dir '+(d.upload_dir||'/')+'.');"
        "}"
        "async function testUpload(){"
        "setText('uploadTestState','starting...');"
        "const r=await fetch('/api/upload/test',{method:'POST'});"
        "if(!r.ok){setText('uploadTestState','Start failed: '+await r.text());return;}"
        "const d=await r.json();"
        "await refreshState(false);"
        "setText('uploadTestState',d.message||'queued');"
        "}"
        "async function uploadReadyFile(){"
        "setText('readyUploadState','starting...');"
        "const r=await fetch('/api/upload/ready',{method:'POST'});"
        "if(!r.ok){setText('readyUploadState','Start failed: '+await r.text());return;}"
        "const d=await r.json();"
        "await refreshState(false);"
        "setText('readyUploadState',d.message||'queued');"
        "}"
        "refreshState(true).catch(e=>{setText('coreState','Load failed: '+e);});"
        "setInterval(()=>{refreshState(false).catch(e=>setText('uploadTestState','Refresh failed: '+e));},3000);"
        "</script></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t settings_api_get_handler(httpd_req_t *req)
{
    echo_config_t config;
    config_store_get_defaults(&config);
    esp_err_t err = config_store_load(&config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Settings API loaded with fallback values: %s", esp_err_to_name(err));
    }

    char json[2048];
    snprintf(json, sizeof(json),
             "{"
             "\"device_name\":\"%s\","
             "\"led_enabled\":%s,"
             "\"record_slice_seconds\":%lu,"
             "\"audio_gain_q8\":%lu,"
             "\"agc_enabled\":%s,"
             "\"agc_target_q8\":%lu,"
             "\"wifi_ssid\":\"%s\","
             "\"wifi_ssid_present\":%s,"
             "\"wifi_password_present\":%s,"
             "\"webdav_url\":\"%s\","
             "\"webdav_username\":\"%s\","
             "\"webdav_url_present\":%s,"
             "\"webdav_username_present\":%s,"
             "\"webdav_password_present\":%s,"
             "\"upload_dir\":\"%s\","
             "\"upload_dir_present\":%s,"
             "\"softap_ssid\":\"%s\","
             "\"softap_ip\":\"192.168.4.1\""
             "}",
             config.device_name,
             config.led_enabled ? "true" : "false",
             (unsigned long)config.record_slice_seconds,
             (unsigned long)config.audio_gain_q8,
             config.agc_enabled ? "true" : "false",
             (unsigned long)config.agc_target_q8,
             config.wifi_ssid,
             config.wifi_ssid[0] != '\0' ? "true" : "false",
             config.wifi_password[0] != '\0' ? "true" : "false",
             config.webdav_url,
             config.webdav_username,
             config.webdav_url[0] != '\0' ? "true" : "false",
             config.webdav_username[0] != '\0' ? "true" : "false",
             config.webdav_password[0] != '\0' ? "true" : "false",
             config.upload_dir,
             config.upload_dir[0] != '\0' ? "true" : "false",
             WEB_AP_SSID);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    echo_app_status_t status;
    char rtc_time[80] = "not ready";
    char *json = malloc(WEB_STATUS_JSON_BUFFER_SIZE);
    const uint64_t uptime_ms = (uint64_t)(esp_timer_get_time() / 1000ULL);
    const size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    const size_t heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
    const size_t internal_heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t psram_heap_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    if (!json) {
        return httpd_resp_send_500(req);
    }

    app_state_get(&status);
    uint64_t audio_last_sync_age_ms = 0;
    if (status.audio_last_sync_uptime_ms > 0 && uptime_ms >= status.audio_last_sync_uptime_ms) {
        audio_last_sync_age_ms = uptime_ms - status.audio_last_sync_uptime_ms;
    }

    if (status.rtc_ready) {
        snprintf(rtc_time, sizeof(rtc_time), "%04d-%02d-%02d %02d:%02d:%02d",
                 status.rtc_time.tm_year + 1900,
                 status.rtc_time.tm_mon + 1,
                 status.rtc_time.tm_mday,
                 status.rtc_time.tm_hour,
                 status.rtc_time.tm_min,
                 status.rtc_time.tm_sec);
    }

    snprintf(json, WEB_STATUS_JSON_BUFFER_SIZE,
             "{"
              "\"usb_present\":%s,"
              "\"ble_enabled\":%s,"
              "\"ble_ready\":%s,"
              "\"ble_advertising\":%s,"
              "\"ble_connected\":%s,"
              "\"ble_device_name\":\"%s\","
              "\"ble_last_error\":\"%s\","
              "\"wifi_enabled\":%s,"
              "\"wifi_ap_active\":%s,"
              "\"wifi_sta_configured\":%s,"
              "\"wifi_sta_connecting\":%s,"
              "\"wifi_sta_connected\":%s,"
              "\"wifi_sntp_syncing\":%s,"
              "\"wifi_time_synced\":%s,"
              "\"wifi_sta_ssid\":\"%s\","
              "\"wifi_sta_ip\":\"%s\","
              "\"wifi_last_error\":\"%s\","
              "\"wifi_ap_info_valid\":%s,"
              "\"wifi_rssi_dbm\":%d,"
              "\"wifi_channel\":%u,"
              "\"uptime_ms\":%" PRIu64 ","
              "\"rtc_ready\":%s,"
              "\"rtc_valid\":%s,"
              "\"rtc_time\":\"%s\","
             "\"rtc_source\":\"%s\","
             "\"rtc_last_error\":\"%s\","
             "\"adc_enabled\":%s,"
             "\"adc_valid\":%s,"
             "\"battery_valid\":%s,"
             "\"adc_raw\":%d,"
             "\"adc_mv\":%d,"
             "\"battery_mv\":%d,"
             "\"adc_sample_count\":%lu,"
             "\"battery_low\":%s,"
             "\"sleep_pending\":%s,"
             "\"sleep_reason\":\"%s\","
             "\"sd_enabled\":%s,"
             "\"sd_inserted\":%s,"
             "\"sd_mounted\":%s,"
             "\"sd_card_name\":\"%s\","
             "\"sd_card_type\":\"%s\","
             "\"sd_capacity_mb\":%" PRIu64 ","
             "\"sd_free_mb\":%" PRIu64 ","
             "\"sd_sector_size\":%lu,"
             "\"sd_bus_width\":%lu,"
             "\"sd_max_freq_khz\":%lu,"
             "\"sd_real_freq_khz\":%d,"
              "\"sd_test_ok\":%s,"
              "\"sd_recording_file_count\":%lu,"
              "\"sd_last_error\":\"%s\","
              "\"file_ready_count\":%lu,"
              "\"file_partial_count\":%lu,"
              "\"file_last_error\":\"%s\","
              "\"audio_enabled\":%s,"
             "\"audio_ready\":%s,"
             "\"audio_recording\":%s,"
              "\"audio_sample_rate_hz\":%lu,"
              "\"audio_bits_per_sample\":%u,"
              "\"audio_channels\":%u,"
              "\"audio_gain_q8\":%lu,"
              "\"audio_agc_gain_q8\":%lu,"
              "\"agc_enabled\":%s,"
              "\"agc_target_q8\":%lu,"
              "\"audio_slice_seconds\":%lu,"
              "\"audio_last_sync_age_ms\":%" PRIu64 ","
              "\"audio_recorded_bytes\":%" PRIu64 ","
              "\"audio_clipped_samples\":%" PRIu64 ","
              "\"audio_peak_level\":%u,"
              "\"audio_average_level\":%u,"
              "\"audio_sound_detected\":%s,"
              "\"audio_record_count\":%lu,"
              "\"audio_last_file\":\"%s\","
              "\"audio_last_error\":\"%s\","
              "\"webdav_test_running\":%s,"
              "\"webdav_auto_enabled\":%s,"
              "\"webdav_auto_running\":%s,"
              "\"webdav_last_http_code\":%d,"
              "\"webdav_last_target\":\"%s\","
              "\"webdav_last_result\":\"%s\","
              "\"webdav_last_error\":\"%s\","
              "\"webdav_last_upload_bytes\":%" PRIu64 ","
              "\"webdav_last_upload_duration_ms\":%" PRIu64 ","
              "\"webdav_last_upload_sd_lock_wait_ms\":%" PRIu64 ","
              "\"webdav_last_upload_connect_ms\":%" PRIu64 ","
              "\"webdav_last_upload_send_ms\":%" PRIu64 ","
              "\"webdav_last_upload_response_ms\":%" PRIu64 ","
              "\"webdav_last_upload_rate_bps\":%lu,"
              "\"webdav_last_upload_write_calls\":%lu,"
              "\"webdav_last_upload_slow_writes\":%lu,"
              "\"webdav_last_upload_avg_write_ms\":%" PRIu64 ","
              "\"webdav_last_upload_max_write_ms\":%" PRIu64 ","
              "\"webdav_auto_last_result\":\"%s\","
              "\"webdav_auto_last_error\":\"%s\","
              "\"webdav_last_delete_target\":\"%s\","
              "\"webdav_last_delete_result\":\"%s\","
              "\"webdav_last_delete_error\":\"%s\","
             "\"chip_model\":\"%s\","
             "\"chip_cores\":%u,"
             "\"chip_revision\":%u,"
             "\"chip_features\":%lu,"
             "\"flash_size_mb\":%lu,"
             "\"psram_initialized\":%s,"
             "\"psram_size_mb\":%lu,"
             "\"heap_free_kb\":%lu,"
             "\"heap_largest_free_kb\":%lu,"
             "\"internal_heap_free_kb\":%lu,"
             "\"psram_heap_free_kb\":%lu,"
             "\"cpu_freq_mhz\":%lu"
             "}",
              status.usb_present ? "true" : "false",
              status.ble_enabled ? "true" : "false",
              status.ble_ready ? "true" : "false",
              status.ble_advertising ? "true" : "false",
              status.ble_connected ? "true" : "false",
              status.ble_device_name,
              status.ble_last_error,
              status.wifi_enabled ? "true" : "false",
              status.wifi_ap_active ? "true" : "false",
              status.wifi_sta_configured ? "true" : "false",
              status.wifi_sta_connecting ? "true" : "false",
              status.wifi_sta_connected ? "true" : "false",
              status.wifi_sntp_syncing ? "true" : "false",
              status.wifi_time_synced ? "true" : "false",
              status.wifi_sta_ssid,
              status.wifi_sta_ip,
              status.wifi_last_error,
              status.wifi_ap_info_valid ? "true" : "false",
              status.wifi_rssi_dbm,
              (unsigned)status.wifi_channel,
              uptime_ms,
              status.rtc_ready ? "true" : "false",
              status.rtc_valid ? "true" : "false",
             rtc_time,
             app_state_time_source_name(status.rtc_source),
             status.rtc_last_error,
             status.adc_enabled ? "true" : "false",
             status.adc_valid ? "true" : "false",
             status.battery_valid ? "true" : "false",
             status.adc_raw,
             status.adc_voltage_mv,
             status.battery_voltage_mv,
             (unsigned long)status.adc_sample_count,
             status.battery_low ? "true" : "false",
             status.sleep_pending ? "true" : "false",
             status.sleep_reason,
             status.sd_enabled ? "true" : "false",
             status.sd_inserted ? "true" : "false",
             status.sd_mounted ? "true" : "false",
             status.sd_card_name,
             status.sd_card_type,
             status.sd_capacity_mb,
             status.sd_free_mb,
             (unsigned long)status.sd_sector_size,
             (unsigned long)status.sd_bus_width,
             (unsigned long)status.sd_max_freq_khz,
              status.sd_real_freq_khz,
              status.sd_test_ok ? "true" : "false",
              (unsigned long)status.sd_recording_file_count,
              status.sd_last_error,
              (unsigned long)status.file_ready_count,
              (unsigned long)status.file_partial_count,
              status.file_last_error,
              status.audio_enabled ? "true" : "false",
             status.audio_ready ? "true" : "false",
             status.audio_recording ? "true" : "false",
              (unsigned long)status.audio_sample_rate_hz,
              (unsigned)status.audio_bits_per_sample,
              (unsigned)status.audio_channels,
              (unsigned long)status.audio_gain_q8,
              (unsigned long)status.audio_agc_gain_q8,
              status.agc_enabled ? "true" : "false",
              (unsigned long)status.agc_target_q8,
              (unsigned long)status.audio_slice_seconds,
              audio_last_sync_age_ms,
              status.audio_recorded_bytes,
              status.audio_clipped_samples,
              (unsigned)status.audio_peak_level,
              (unsigned)status.audio_average_level,
               status.audio_sound_detected ? "true" : "false",
               (unsigned long)status.audio_record_count,
               status.audio_last_file,
               status.audio_last_error,
              status.webdav_test_running ? "true" : "false",
              status.webdav_auto_enabled ? "true" : "false",
              status.webdav_auto_running ? "true" : "false",
              status.webdav_last_http_code,
              status.webdav_last_target,
              status.webdav_last_result,
              status.webdav_last_error,
              status.webdav_last_upload_bytes,
              status.webdav_last_upload_duration_ms,
              status.webdav_last_upload_sd_lock_wait_ms,
              status.webdav_last_upload_connect_ms,
              status.webdav_last_upload_send_ms,
              status.webdav_last_upload_response_ms,
              (unsigned long)status.webdav_last_upload_rate_bps,
              (unsigned long)status.webdav_last_upload_write_calls,
              (unsigned long)status.webdav_last_upload_slow_writes,
              status.webdav_last_upload_avg_write_ms,
              status.webdav_last_upload_max_write_ms,
              status.webdav_auto_last_result,
              status.webdav_auto_last_error,
              status.webdav_last_delete_target,
              status.webdav_last_delete_result,
              status.webdav_last_delete_error,
              status.chip_model,
             (unsigned)status.chip_cores,
             (unsigned)status.chip_revision,
             (unsigned long)status.chip_features,
             (unsigned long)status.flash_size_mb,
             status.psram_initialized ? "true" : "false",
             (unsigned long)status.psram_size_mb,
             (unsigned long)(heap_free / 1024),
             (unsigned long)(heap_largest / 1024),
             (unsigned long)(internal_heap_free / 1024),
             (unsigned long)(psram_heap_free / 1024),
             (unsigned long)status.cpu_freq_mhz);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t ret = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);

    return ret;
}

static bool is_allowed_audio_gain(uint32_t gain_q8)
{
    return config_store_is_audio_gain_allowed(gain_q8);
}

static bool is_allowed_record_slice_seconds(uint32_t slice_seconds)
{
    return config_store_is_record_slice_seconds_allowed(slice_seconds);
}

static bool is_allowed_device_name(const char *device_name)
{
    return config_store_is_device_name_allowed(device_name);
}

static bool is_allowed_webdav_url(const char *webdav_url)
{
    return config_store_is_webdav_url_allowed(webdav_url);
}

static bool is_allowed_upload_dir(const char *upload_dir)
{
    return config_store_is_upload_dir_allowed(upload_dir);
}

static int url_decode_hex_nibble(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }

    return -1;
}

static void url_decode_inplace(char *text)
{
    char *src = text;
    char *dst = text;

    if (!text) {
        return;
    }

    while (*src != '\0') {
        if (*src == '%') {
            int hi = url_decode_hex_nibble(src[1]);
            int lo = url_decode_hex_nibble(src[2]);
            if (hi >= 0 && lo >= 0) {
                *dst++ = (char)((hi << 4) | lo);
                src += 3;
                continue;
            }
        }

        if (*src == '+') {
            *dst++ = ' ';
        } else {
            *dst++ = *src;
        }
        src++;
    }

    *dst = '\0';
}

static esp_err_t read_form_body(httpd_req_t *req, char *body, size_t body_size)
{
    int remaining = req ? req->content_len : 0;
    int offset = 0;

    if (!req || !body || body_size == 0 || remaining <= 0 || remaining >= (int)body_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    while (remaining > 0) {
        int chunk = remaining;
        int available = (int)body_size - 1 - offset;
        if (chunk > available) {
            chunk = available;
        }

        int received = httpd_req_recv(req, body + offset, chunk);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            return ESP_FAIL;
        }

        offset += received;
        remaining -= received;
    }

    body[offset] = '\0';
    return ESP_OK;
}

static esp_err_t form_get_value(const char *body, const char *key,
                                char *out, size_t out_size, bool required)
{
    esp_err_t err = httpd_query_key_value(body, key, out, out_size);
    if (err != ESP_OK) {
        if (!required && err == ESP_ERR_NOT_FOUND) {
            return ESP_ERR_NOT_FOUND;
        }
        return err;
    }

    url_decode_inplace(out);
    return ESP_OK;
}

static void trim_ascii_whitespace_inplace(char *text)
{
    if (!text) {
        return;
    }

    char *start = text;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') {
        start++;
    }

    if (start != text) {
        memmove(text, start, strlen(start) + 1);
    }

    size_t len = strlen(text);
    while (len > 0) {
        char ch = text[len - 1];
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
            break;
        }
        text[--len] = '\0';
    }
}

static esp_err_t audio_gain_post_handler(httpd_req_t *req)
{
    char query[64] = {0};
    char value[16] = {0};

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "value", value, sizeof(value)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing value");
    }

    char *end = NULL;
    uint32_t gain_q8 = strtoul(value, &end, 10);
    if (!end || *end != '\0' || !is_allowed_audio_gain(gain_q8)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid gain");
    }

    esp_err_t err = config_store_set_audio_gain(gain_q8);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save audio gain: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
    }

    app_state_update_audio_gain(gain_q8);
    ESP_LOGI(TAG, "Audio gain set to %lu.%02lux",
             (unsigned long)(gain_q8 / AUDIO_GAIN_Q8_ONE),
             (unsigned long)(((gain_q8 % AUDIO_GAIN_Q8_ONE) * 100) / AUDIO_GAIN_Q8_ONE));

    char json[48];
    snprintf(json, sizeof(json), "{\"ok\":true,\"audio_gain_q8\":%lu}", (unsigned long)gain_q8);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t tasks_api_get_handler(httpd_req_t *req)
{
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    const UBaseType_t task_slots = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *tasks = calloc(task_slots, sizeof(TaskStatus_t));
    if (!tasks) {
        return httpd_resp_send_500(req);
    }

    uint32_t runtime_counter = 0;
    const UBaseType_t task_count = uxTaskGetSystemState(tasks, task_slots, &runtime_counter);
    const size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    const size_t heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
    const size_t internal_heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t psram_heap_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    size_t json_capacity = 512 + ((size_t)task_count * 240);
    char *json = malloc(json_capacity);
    if (!json) {
        free(tasks);
        return httpd_resp_send_500(req);
    }

    size_t offset = (size_t)snprintf(json, json_capacity,
                                     "{"
                                     "\"trace_enabled\":true,"
                                     "\"task_count\":%lu,"
                                     "\"heap_free_bytes\":%lu,"
                                     "\"heap_largest_free_bytes\":%lu,"
                                     "\"internal_heap_free_bytes\":%lu,"
                                     "\"psram_heap_free_bytes\":%lu,"
                                     "\"tasks\":[",
                                     (unsigned long)task_count,
                                     (unsigned long)heap_free,
                                     (unsigned long)heap_largest,
                                     (unsigned long)internal_heap_free,
                                     (unsigned long)psram_heap_free);

    for (UBaseType_t index = 0; index < task_count && offset < json_capacity; ++index) {
        const size_t configured_stack_bytes = known_task_stack_bytes(tasks[index].pcTaskName);
        const size_t min_free_stack_bytes = (size_t)tasks[index].usStackHighWaterMark * sizeof(StackType_t);
        const size_t peak_used_stack_bytes =
            configured_stack_bytes > min_free_stack_bytes ?
                configured_stack_bytes - min_free_stack_bytes : 0;

        offset += (size_t)snprintf(json + offset, json_capacity - offset,
                                   "%s{"
                                   "\"name\":\"%s\","
                                   "\"state\":\"%s\","
                                   "\"priority\":%lu,"
                                   "\"task_number\":%lu,"
                                   "\"configured_stack_known\":%s,"
                                   "\"configured_stack_bytes\":%lu,"
                                   "\"min_free_stack_bytes\":%lu,"
                                   "\"peak_used_stack_bytes\":%lu"
                                   "}",
                                   index == 0 ? "" : ",",
                                   tasks[index].pcTaskName,
                                   task_state_name(tasks[index].eCurrentState),
                                   (unsigned long)tasks[index].uxCurrentPriority,
                                   (unsigned long)tasks[index].xTaskNumber,
                                   configured_stack_bytes > 0 ? "true" : "false",
                                   (unsigned long)configured_stack_bytes,
                                   (unsigned long)min_free_stack_bytes,
                                   (unsigned long)peak_used_stack_bytes);
    }

    if (offset < json_capacity) {
        snprintf(json + offset, json_capacity - offset, "]}");
    }

    free(tasks);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t response_err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return response_err;
#else
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_sendstr(req,
                              "{\"trace_enabled\":false,\"error\":\"CONFIG_FREERTOS_USE_TRACE_FACILITY is disabled\"}");
#endif
}

static esp_err_t settings_core_post_handler(httpd_req_t *req)
{
    char query[384] = {0};
    char device_name[CONFIG_STORE_DEVICE_NAME_MAX_LEN] = {0};
    char gain_value[16] = {0};
    char agc_en_value[8] = {0};
    char agc_target_value[16] = {0};
    char slice_value[16] = {0};
    char led_value[8] = {0};

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing query");
    }
    if (httpd_query_key_value(query, "device_name", device_name, sizeof(device_name)) != ESP_OK ||
        httpd_query_key_value(query, "audio_gain_q8", gain_value, sizeof(gain_value)) != ESP_OK ||
        httpd_query_key_value(query, "agc_enabled", agc_en_value, sizeof(agc_en_value)) != ESP_OK ||
        httpd_query_key_value(query, "agc_target_q8", agc_target_value, sizeof(agc_target_value)) != ESP_OK ||
        httpd_query_key_value(query, "record_slice_seconds", slice_value, sizeof(slice_value)) != ESP_OK ||
        httpd_query_key_value(query, "led_enabled", led_value, sizeof(led_value)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing value");
    }

    char *end = NULL;
    uint32_t gain_q8 = strtoul(gain_value, &end, 10);
    if (!end || *end != '\0' || !is_allowed_audio_gain(gain_q8)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid gain");
    }

    end = NULL;
    uint32_t slice_seconds = strtoul(slice_value, &end, 10);
    if (!end || *end != '\0' || !is_allowed_record_slice_seconds(slice_seconds)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid slice");
    }

    if (!is_allowed_device_name(device_name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid device name");
    }

    bool agc_enabled = false;
    if (strcmp(agc_en_value, "1") == 0) {
        agc_enabled = true;
    } else if (strcmp(agc_en_value, "0") != 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid agc enabled");
    }

    end = NULL;
    uint32_t agc_target_q8 = strtoul(agc_target_value, &end, 10);
    if (!end || *end != '\0' || !config_store_is_agc_target_allowed(agc_target_q8)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid agc target");
    }

    bool led_enabled = false;
    if (strcmp(led_value, "1") == 0) {
        led_enabled = true;
    } else if (strcmp(led_value, "0") != 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid led value");
    }

    echo_config_t config;
    config_store_get_defaults(&config);
    esp_err_t load_err = config_store_load(&config);
    if (load_err != ESP_OK) {
        ESP_LOGW(TAG, "Saving settings with fallback-loaded config: %s", esp_err_to_name(load_err));
    }

    strlcpy(config.device_name, device_name, sizeof(config.device_name));
    config.audio_gain_q8 = gain_q8;
    config.agc_enabled = agc_enabled ? 1 : 0;
    config.agc_target_q8 = agc_target_q8;
    config.record_slice_seconds = slice_seconds;
    config.led_enabled = led_enabled;

    esp_err_t err = config_store_save(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save core settings: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
    }

    app_state_update_audio_gain(gain_q8);
    app_state_update_agc_enabled(agc_enabled ? 1 : 0);
    app_state_update_agc_target(agc_target_q8);
    app_state_update_audio_slice_seconds(slice_seconds);
    status_led_set_enabled(led_enabled);
    ble_config_apply_device_name(config.device_name);
    ESP_LOGI(TAG, "Core settings saved: name=%s gain=%lu slice=%lu led=%s",
             config.device_name,
             (unsigned long)config.audio_gain_q8,
             (unsigned long)config.record_slice_seconds,
             config.led_enabled ? "on" : "off");

    char json[256];
    snprintf(json, sizeof(json),
             "{"
             "\"ok\":true,"
             "\"device_name\":\"%s\","
             "\"audio_gain_q8\":%lu,"
             "\"agc_enabled\":%s,"
             "\"agc_target_q8\":%lu,"
             "\"record_slice_seconds\":%lu,"
             "\"led_enabled\":%s"
             "}",
             config.device_name,
             (unsigned long)config.audio_gain_q8,
             config.agc_enabled ? "true" : "false",
             (unsigned long)config.agc_target_q8,
             (unsigned long)config.record_slice_seconds,
             config.led_enabled ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t settings_wifi_post_handler(httpd_req_t *req)
{
    char form[512] = {0};
    char wifi_ssid[CONFIG_STORE_WIFI_SSID_MAX_LEN] = {0};
    char wifi_password[CONFIG_STORE_WIFI_PASSWORD_MAX_LEN] = {0};
    char clear_value[8] = {0};
    bool clear_password = false;
    bool has_new_password = false;

    esp_err_t err = read_form_body(req, form, sizeof(form));
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid body");
    }

    err = form_get_value(form, "wifi_ssid", wifi_ssid, sizeof(wifi_ssid), true);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid too long");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
    }

    err = form_get_value(form, "wifi_password", wifi_password, sizeof(wifi_password), false);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "password too long");
    }
    if (err == ESP_OK) {
        has_new_password = true;
    } else if (err != ESP_ERR_NOT_FOUND) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid password");
    }

    err = form_get_value(form, "clear_wifi_password", clear_value, sizeof(clear_value), false);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid clear flag");
    }
    if (err == ESP_OK) {
        if (strcmp(clear_value, "1") == 0) {
            clear_password = true;
        } else if (strcmp(clear_value, "0") != 0 && clear_value[0] != '\0') {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid clear flag");
        }
    } else if (err != ESP_ERR_NOT_FOUND) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid clear flag");
    }

    echo_config_t config;
    config_store_get_defaults(&config);
    esp_err_t load_err = config_store_load(&config);
    if (load_err != ESP_OK) {
        ESP_LOGW(TAG, "Saving WiFi settings with fallback-loaded config: %s",
                 esp_err_to_name(load_err));
    }

    strlcpy(config.wifi_ssid, wifi_ssid, sizeof(config.wifi_ssid));
    if (wifi_ssid[0] == '\0' || clear_password) {
        config.wifi_password[0] = '\0';
    } else if (has_new_password && wifi_password[0] != '\0') {
        strlcpy(config.wifi_password, wifi_password, sizeof(config.wifi_password));
    }

    err = config_store_save(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save WiFi settings: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
    }

    wifi_manager_reload_from_store();
    ESP_LOGI(TAG, "WiFi settings saved: ssid=%s password=%s",
             config.wifi_ssid[0] != '\0' ? config.wifi_ssid : "<cleared>",
             config.wifi_password[0] != '\0' ? "stored" : "empty");

    char json[192];
    snprintf(json, sizeof(json),
             "{"
             "\"ok\":true,"
             "\"wifi_ssid\":\"%s\","
             "\"wifi_password_present\":%s,"
             "\"clear_wifi_password\":%s"
             "}",
             config.wifi_ssid,
             config.wifi_password[0] != '\0' ? "true" : "false",
             clear_password ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t settings_webdav_post_handler(httpd_req_t *req)
{
    char form[1024] = {0};
    char webdav_url[CONFIG_STORE_WEBDAV_URL_MAX_LEN] = {0};
    char webdav_username[CONFIG_STORE_WEBDAV_USERNAME_MAX_LEN] = {0};
    char webdav_password[CONFIG_STORE_WEBDAV_PASSWORD_MAX_LEN] = {0};
    char upload_dir[CONFIG_STORE_UPLOAD_DIR_MAX_LEN] = {0};
    char clear_value[8] = {0};
    bool clear_password = false;
    bool has_new_password = false;

    esp_err_t err = read_form_body(req, form, sizeof(form));
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid body");
    }

    err = form_get_value(form, "webdav_url", webdav_url, sizeof(webdav_url), true);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "url too long");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing url");
    }

    err = form_get_value(form, "webdav_username", webdav_username, sizeof(webdav_username), true);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "username too long");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing username");
    }

    err = form_get_value(form, "webdav_password", webdav_password, sizeof(webdav_password), false);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "password too long");
    }
    if (err == ESP_OK) {
        has_new_password = true;
    } else if (err != ESP_ERR_NOT_FOUND) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid password");
    }

    err = form_get_value(form, "upload_dir", upload_dir, sizeof(upload_dir), false);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "upload dir too long");
    }
    if (err == ESP_ERR_NOT_FOUND || upload_dir[0] == '\0') {
        strlcpy(upload_dir, "/", sizeof(upload_dir));
    } else if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid upload dir");
    }

    err = form_get_value(form, "clear_webdav_password", clear_value, sizeof(clear_value), false);
    if (err == ESP_ERR_HTTPD_RESULT_TRUNC) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid clear flag");
    }
    if (err == ESP_OK) {
        if (strcmp(clear_value, "1") == 0) {
            clear_password = true;
        } else if (strcmp(clear_value, "0") != 0 && clear_value[0] != '\0') {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid clear flag");
        }
    } else if (err != ESP_ERR_NOT_FOUND) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid clear flag");
    }

    trim_ascii_whitespace_inplace(webdav_url);
    trim_ascii_whitespace_inplace(webdav_username);
    trim_ascii_whitespace_inplace(upload_dir);

    if (!is_allowed_webdav_url(webdav_url)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid webdav url");
    }
    if (!is_allowed_upload_dir(upload_dir)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid upload dir");
    }

    echo_config_t config;
    config_store_get_defaults(&config);
    esp_err_t load_err = config_store_load(&config);
    if (load_err != ESP_OK) {
        ESP_LOGW(TAG, "Saving WebDAV settings with fallback-loaded config: %s",
                 esp_err_to_name(load_err));
    }

    strlcpy(config.webdav_url, webdav_url, sizeof(config.webdav_url));
    strlcpy(config.webdav_username, webdav_username, sizeof(config.webdav_username));
    strlcpy(config.upload_dir, upload_dir, sizeof(config.upload_dir));
    if (clear_password) {
        config.webdav_password[0] = '\0';
    } else if (has_new_password && webdav_password[0] != '\0') {
        strlcpy(config.webdav_password, webdav_password, sizeof(config.webdav_password));
    }

    err = config_store_save(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save WebDAV settings: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "save failed");
    }

    ESP_LOGI(TAG, "WebDAV settings saved: url=%s user=%s dir=%s password=%s",
             config.webdav_url[0] != '\0' ? config.webdav_url : "<cleared>",
             config.webdav_username[0] != '\0' ? config.webdav_username : "<empty>",
             config.upload_dir,
             config.webdav_password[0] != '\0' ? "stored" : "empty");
    webdav_client_notify_config_changed();

    char json[640];
    snprintf(json, sizeof(json),
             "{"
             "\"ok\":true,"
             "\"webdav_url\":\"%s\","
             "\"webdav_username\":\"%s\","
             "\"webdav_password_present\":%s,"
             "\"upload_dir\":\"%s\""
             "}",
             config.webdav_url,
             config.webdav_username,
             config.webdav_password[0] != '\0' ? "true" : "false",
             config.upload_dir);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t upload_test_post_handler(httpd_req_t *req)
{
    esp_err_t err = webdav_client_request_test_upload();
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "test upload already running", HTTPD_RESP_USE_STRLEN);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WebDAV test upload: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "start failed");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req,
                              "{\"ok\":true,\"message\":\"test upload queued\"}");
}

static esp_err_t upload_ready_post_handler(httpd_req_t *req)
{
    esp_err_t err = webdav_client_request_ready_upload();
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_send(req, "upload already running", HTTPD_RESP_USE_STRLEN);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start WebDAV READY upload: %s", esp_err_to_name(err));
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "start failed");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req,
                              "{\"ok\":true,\"message\":\"ready upload queued\"}");
}

/* ── File browser helpers ───────────────────────────────────────────── */

static bool is_safe_filename(const char *name)
{
    if (!name || !*name) {
        return false;
    }
    if (strchr(name, '/') || strchr(name, '\\') || strstr(name, "..")) {
        return false;
    }
    return true;
}

static bool match_recording_file(const char *name, const char *recording_file)
{
    if (!recording_file || !recording_file[0]) {
        return false;
    }
    const char *last = strrchr(recording_file, '/');
    if (last) {
        last++;
    } else {
        last = recording_file;
    }
    return strcmp(name, last) == 0;
}

/* ── /files page ────────────────────────────────────────────────────── */

static esp_err_t files_page_handler(httpd_req_t *req)
{
    static const char page[] =
        "<!doctype html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>EchoSync Files</title>"
        "<style>"
        ":root{color-scheme:light}"
        "*{box-sizing:border-box}"
        "body{font-family:Arial,sans-serif;margin:0;background:#f3f6fb;color:#172033}"
        "main{max-width:1120px;margin:0 auto;padding:24px}"
        "header{display:flex;justify-content:space-between;align-items:flex-start;gap:16px;margin-bottom:18px}"
        "h1{font-size:30px;margin:4px 0 6px}"
        "h2{font-size:14px;margin:0 0 12px;color:#667085;font-weight:700;letter-spacing:0;text-transform:uppercase}"
        "a{color:#2563eb;text-decoration:none;font-size:14px}"
        ".eyebrow{font-size:12px;color:#667085;text-transform:uppercase}"
        ".summary{font-size:14px;color:#475467;line-height:1.5}"
        ".panel{background:#fff;border:1px solid #d8dee9;border-radius:8px;padding:16px}"
        ".section{margin-top:18px}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(240px,1fr));gap:12px}"
        "table{width:100%;border-collapse:collapse;font-size:13px}"
        "th,td{text-align:left;padding:6px 0;border-bottom:1px solid #e7ecf3}"
        "th{color:#667085;font-weight:600;font-size:11px;text-transform:uppercase}"
        "td.name{max-width:260px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
        "td.size,td.date{color:#667085;font-size:12px;white-space:nowrap}"
        "td.act{text-align:right;white-space:nowrap}"
        ".tag{display:inline-block;padding:1px 6px;border-radius:3px;font-size:11px;margin-right:4px;background:#fef0c7;color:#93370d}"
        ".btn{display:inline-block;padding:4px 12px;border:none;border-radius:4px;font-size:12px;cursor:pointer;text-decoration:none;margin-left:4px}"
        ".btn-dl{background:#2563eb;color:#fff}"
        ".btn-del{background:#d92d20;color:#fff}"
        ".btn-del:disabled{opacity:.3;cursor:not-allowed}"
        ".empty{color:#667085;padding:20px 0;text-align:center}"
        ".note{margin-top:18px;color:#667085;font-size:14px;line-height:1.5}"
        "@media (max-width:860px){main{padding:16px}}"
        "</style></head><body><main>"
        "<header><div><div class=\"eyebrow\">EchoSync</div><h1>Files</h1><div class=\"summary\" id=\"summary\">SD Card browser</div></div>"
        "<div><a href=\"/\">Debug Panel</a> | <a href=\"/settings\">Settings</a> | <a href=\"/tasks\">Tasks</a> | <a href=\"/files\">Files</a></div></header>"
        "<section class=\"section\"><h2>Recordings</h2><div class=\"panel\">"
        "<table><thead><tr><th>Name</th><th>Size</th><th>Date</th><th></th></tr></thead>"
        "<tbody id=\"tbody\"><tr><td class=\"empty\" colspan=\"4\">Loading...</td></tr></tbody>"
        "</table></div></section>"
        "<p class=\"note\" id=\"note\">Refreshing every 2 seconds.</p>"
        "<script>"
        "function setText(id,t){document.getElementById(id).textContent=t;}"
        "async function load(){"
        "try{"
        "const r=await fetch('/api/files/list',{cache:'no-store'});"
        "const d=await r.json();"
        "const tbody=document.getElementById('tbody');"
        "setText('summary',(d.files?d.files.length:0)+' file(s) on SD card');"
        "if(!d.files||!d.files.length){tbody.innerHTML='<tr><td class=\"empty\" colspan=\"4\">No files on SD card</td></tr>';return;}"
        "tbody.innerHTML=d.files.map(f=>{"
        "const isRec=f.recording?'<span class=\"tag\">rec</span>':'';"
        "const isPart=f.part?'<span class=\"tag\" style=\"background:#dbeafe;color:#1e40af\">part</span>':'';"
        "const dl=f.part?'':'<a class=\"btn btn-dl\" href=\"/api/files/download?name='+encodeURIComponent(f.name)+'\">DL</a>';"
        "const del=(f.recording||f.part)?'<button class=\"btn btn-del\" disabled>del</button>':'<button class=\"btn btn-del\" onclick=\"delFile(\\''+f.name+'\\')\">del</button>';"
        "return '<tr><td class=\"name\">'+isRec+' '+isPart+' '+f.name+'</td><td class=\"size\">'+f.size_text+'</td><td class=\"date\">'+f.date_text+'</td><td class=\"act\">'+dl+del+'</td></tr>';"
        "}).join('');"
        "}catch(e){setText('summary','Load failed');document.getElementById('tbody').innerHTML='<tr><td class=\"empty\" colspan=\"4\">Load failed: '+e+'</td></tr>';}"
        "}"
        "async function delFile(name){"
        "if(!confirm('Delete '+name+'?'))return;"
        "try{"
        "const r=await fetch('/api/files/delete',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'name='+encodeURIComponent(name)});"
        "const d=await r.json();"
        "if(!d.ok)alert('Delete failed: '+(d.error||'unknown'));"
        "load();"
        "}catch(e){alert('Delete failed: '+e);}"
        "}"
        "setInterval(load,2000);load();"
        "</script></main></body></html>";

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

/* ── /api/files/list ────────────────────────────────────────────────── */

static esp_err_t files_list_handler(httpd_req_t *req)
{
    if (!sd_card_is_mounted()) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"files\":[],\"error\":\"SD card not mounted\"}");
    }

    esp_err_t lock_err = sd_card_lock(pdMS_TO_TICKS(2000));
    if (lock_err != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"files\":[],\"error\":\"SD card busy\"}");
    }

    DIR *dir = opendir(SD_MOUNT_POINT);
    if (!dir) {
        sd_card_unlock();
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"files\":[],\"error\":\"cannot open directory\"}");
    }

    // first pass: count entries
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type != DT_REG) {
            continue;
        }
        const char *name = entry->d_name;
        count++;
    }
    rewinddir(dir);

    char **names = malloc((size_t)count * sizeof(char *));
    if (!names) {
        closedir(dir);
        sd_card_unlock();
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }

    int idx = 0;
    while ((entry = readdir(dir)) != NULL && idx < count) {
        if (entry->d_type != DT_REG) {
            continue;
        }
        const char *name = entry->d_name;
        names[idx] = strdup(name);
        if (names[idx]) {
            idx++;
        }
    }
    count = idx;
    closedir(dir);
    sd_card_unlock();

    // build JSON
    size_t json_cap = 256 + (size_t)count * 256;
    char *json = malloc(json_cap);
    if (!json) {
        for (int i = 0; i < count; i++) {
            free(names[i]);
        }
        free(names);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }

    size_t off = (size_t)snprintf(json, json_cap, "{\"files\":[");
    bool first = true;

    echo_app_status_t rec_status;
    app_state_get(&rec_status);
    const char *recording_file = (rec_status.audio_recording && rec_status.audio_last_file[0])
        ? rec_status.audio_last_file : NULL;

    for (int i = 0; i < count; i++) {
        char path[256];
        snprintf(path, sizeof(path), "%s/%s", SD_MOUNT_POINT, names[i]);

        struct stat st;
        int64_t size_bytes = -1;
        time_t mtime = 0;
        if (stat(path, &st) == 0) {
            size_bytes = (int64_t)st.st_size;
            mtime = st.st_mtime;
        }

        int recording = match_recording_file(names[i], recording_file) ? 1 : 0;
        size_t name_len = strlen(names[i]);
        int is_part = (name_len > 5 && strcmp(names[i] + name_len - 5, ".part") == 0) ? 1 : 0;
        char size_text[32] = "-";
        if (size_bytes >= 0) {
            if (size_bytes < 1024) {
                snprintf(size_text, sizeof(size_text), "%lld B", (long long)size_bytes);
            } else if (size_bytes < 1048576) {
                snprintf(size_text, sizeof(size_text), "%.1f KB", (double)size_bytes / 1024.0);
            } else {
                snprintf(size_text, sizeof(size_text), "%.2f MB", (double)size_bytes / 1048576.0);
            }
        }

        char date_text[32] = "-";
        if (mtime > 1735689600) {  // 2025-01-01, filter pre-project bogus dates
            struct tm tm_buf;
            localtime_r(&mtime, &tm_buf);
            strftime(date_text, sizeof(date_text), "%Y-%m-%d %H:%M", &tm_buf);
        }

        if (!first) {
            json[off++] = ',';
        }
        first = false;

        int written = snprintf(json + off, json_cap - off,
                               "{\"name\":\"%s\",\"size\":%lld,\"size_text\":\"%s\","
                               "\"mtime\":%ld,\"date_text\":\"%s\",\"recording\":%s,\"part\":%s}",
                               names[i], (long long)size_bytes, size_text,
                               (long)mtime, date_text,
                               recording ? "true" : "false",
                               is_part ? "true" : "false");
        if (written > 0) {
            off += (size_t)written;
        }

        free(names[i]);
    }
    free(names);

    snprintf(json + off, json_cap - off, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t ret = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return ret;
}

/* ── /api/files/download?name=... ───────────────────────────────────── */

static esp_err_t files_download_handler(httpd_req_t *req)
{
    char name[128] = {0};
    size_t uri_len = httpd_req_get_url_query_len(req) + 1;
    if (uri_len > 1) {
        char *query = malloc(uri_len);
        if (query) {
            if (httpd_req_get_url_query_str(req, query, uri_len) == ESP_OK) {
                httpd_query_key_value(query, "name", name, sizeof(name));
            }
            free(query);
        }
    }

    if (!is_safe_filename(name)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid or unsafe filename");
        return ESP_FAIL;
    }

    size_t name_len = strlen(name);
    if (name_len > 5 && strcmp(name + name_len - 5, ".part") == 0) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "cannot download active recording");
        return ESP_FAIL;
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/%s", SD_MOUNT_POINT, name);

    sd_card_begin_session(pdMS_TO_TICKS(2000));

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        sd_card_end_session();
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "file not found");
        return ESP_FAIL;
    }

    char content_disposition[320];
    snprintf(content_disposition, sizeof(content_disposition),
             "attachment; filename=\"%s\"", name);

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", content_disposition);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    uint8_t buf[1024];
    size_t nread;
    while ((nread = fread(buf, 1, sizeof(buf), fp)) > 0) {
        if (httpd_resp_send_chunk(req, (const char *)buf, nread) != ESP_OK) {
            fclose(fp);
            sd_card_end_session();
            return ESP_FAIL;
        }
    }
    httpd_resp_send_chunk(req, NULL, 0);

    fclose(fp);
    sd_card_end_session();
    return ESP_OK;
}

/* ── /api/files/delete ──────────────────────────────────────────────── */

static esp_err_t files_delete_handler(httpd_req_t *req)
{
    char name[128] = {0};
    char content_type[64] = {0};

    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) == ESP_OK) {
        char buf[256] = {0};
        int received = httpd_req_recv(req, buf, sizeof(buf) - 1);
        if (received > 0) {
            buf[received] = '\0';
            if (strncmp(content_type, "application/x-www-form-urlencoded", 33) == 0) {
                httpd_query_key_value(buf, "name", name, sizeof(name));
            } else {
                // try raw body as name
                strlcpy(name, buf, sizeof(name));
            }
        }
    }

    if (!is_safe_filename(name)) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"invalid or unsafe filename\"}");
    }

    size_t len = strlen(name);
    if (len > 5 && strcmp(name + len - 5, ".part") == 0) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"cannot delete active recording\"}");
    }

    echo_app_status_t del_status;
    app_state_get(&del_status);
    if (match_recording_file(name,
            (del_status.audio_recording && del_status.audio_last_file[0])
                ? del_status.audio_last_file : NULL)) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"cannot delete active recording\"}");
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/%s", SD_MOUNT_POINT, name);

    esp_err_t lock_err = sd_card_lock(pdMS_TO_TICKS(2000));
    if (lock_err != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"SD card busy\"}");
    }

    if (remove(path) != 0) {
        sd_card_unlock();
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"delete failed\"}");
    }

    sd_card_unlock();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* ── URI definitions ────────────────────────────────────────────────── */

static const httpd_uri_t s_root_uri = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = root_get_handler,
};

static const httpd_uri_t s_settings_uri = {
    .uri = "/settings",
    .method = HTTP_GET,
    .handler = settings_get_handler,
};

static const httpd_uri_t s_tasks_uri = {
    .uri = "/tasks",
    .method = HTTP_GET,
    .handler = tasks_get_handler,
};

static const httpd_uri_t s_status_uri = {
    .uri = "/api/status",
    .method = HTTP_GET,
    .handler = status_get_handler,
};

static const httpd_uri_t s_tasks_api_uri = {
    .uri = "/api/tasks",
    .method = HTTP_GET,
    .handler = tasks_api_get_handler,
};

static const httpd_uri_t s_settings_api_uri = {
    .uri = "/api/settings",
    .method = HTTP_GET,
    .handler = settings_api_get_handler,
};

static const httpd_uri_t s_settings_core_uri = {
    .uri = "/api/settings/core",
    .method = HTTP_POST,
    .handler = settings_core_post_handler,
};

static const httpd_uri_t s_settings_wifi_uri = {
    .uri = "/api/settings/wifi",
    .method = HTTP_POST,
    .handler = settings_wifi_post_handler,
};

static const httpd_uri_t s_settings_webdav_uri = {
    .uri = "/api/settings/webdav",
    .method = HTTP_POST,
    .handler = settings_webdav_post_handler,
};

static const httpd_uri_t s_upload_test_uri = {
    .uri = "/api/upload/test",
    .method = HTTP_POST,
    .handler = upload_test_post_handler,
};

static const httpd_uri_t s_upload_ready_uri = {
    .uri = "/api/upload/ready",
    .method = HTTP_POST,
    .handler = upload_ready_post_handler,
};

static const httpd_uri_t s_audio_gain_uri = {
    .uri = "/api/audio/gain",
    .method = HTTP_POST,
    .handler = audio_gain_post_handler,
};

static const httpd_uri_t s_files_uri = {
    .uri = "/files",
    .method = HTTP_GET,
    .handler = files_page_handler,
};

static const httpd_uri_t s_files_list_uri = {
    .uri = "/api/files/list",
    .method = HTTP_GET,
    .handler = files_list_handler,
};

static const httpd_uri_t s_files_download_uri = {
    .uri = "/api/files/download",
    .method = HTTP_GET,
    .handler = files_download_handler,
};

static const httpd_uri_t s_files_delete_uri = {
    .uri = "/api/files/delete",
    .method = HTTP_POST,
    .handler = files_delete_handler,
};

static httpd_handle_t start_webserver(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = 20;

    ESP_ERROR_CHECK(httpd_start(&server, &config));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_root_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_settings_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_tasks_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_files_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_status_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_tasks_api_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_files_list_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_files_download_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_files_delete_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_settings_api_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_settings_core_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_settings_wifi_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_settings_webdav_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_upload_test_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_upload_ready_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &s_audio_gain_uri));

    ESP_LOGI(TAG, "HTTP server started at http://192.168.4.1/");

    return server;
}
#endif

void web_server_start(void)
{
#if ECHO_FEATURE_WEB_SERVER
    start_webserver();
#else
    ESP_LOGI(TAG, "Web server is disabled");
#endif
}
