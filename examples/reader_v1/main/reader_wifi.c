/**
 * @file reader_wifi.c
 * @brief APSTA Wi-Fi Portal: Live ESCR Screen Mirror, Virtual Remote Control,
 *        Plan A Phone Wi-Fi Scan/Setup, Book/Font Upload, RTC Sync, and Web OTA.
 */

#include "reader_wifi.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_sntp.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <sdkconfig.h>

#include <reader_v1_board.h>

#include "reader_config.h"
#include "reader_display.h"
#include "reader_ota.h"
#include "reader_power.h"
#include "reader_storage.h"
#include "reader_types.h"

static const char* TAG = "reader_wifi";

#ifndef CONFIG_READER_WIFI_AP_SSID
#define CONFIG_READER_WIFI_AP_SSID "EPDiy-Reader-V1"
#endif
#ifndef CONFIG_READER_WIFI_AP_PASS
#define CONFIG_READER_WIFI_AP_PASS "12345678"
#endif
#ifndef CONFIG_READER_NTP_TZ_OFFSET_HOURS
#define CONFIG_READER_NTP_TZ_OFFSET_HOURS 8
#endif

#define WIFI_BIT_CONNECTED (1u << 0)
#define WIFI_BIT_FAILED (1u << 1)

static reader_wifi_status_t g_st;
static QueueHandle_t g_evt_q = NULL;
static httpd_handle_t g_httpd = NULL;
static esp_netif_t* g_sta_netif = NULL;
static esp_netif_t* g_ap_netif = NULL;
static EventGroupHandle_t g_wifi_eg = NULL;
static esp_event_handler_instance_t g_wifi_evt_inst = NULL;
static esp_event_handler_instance_t g_ip_evt_inst = NULL;
static int g_sta_retries = 0;
static bool g_sntp_started = false;

/* ============================================================================
 * All-in-One Mobile Web Portal (Live E-Paper Mirror + Remote + Plan A Wi-Fi + Books + OTA)
 * ============================================================================ */

static const char PORTAL_HTML[]
    = "<!doctype html><html><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>EPDiy-Reader V1</title>"
      "<style>"
      "body{font-family:system-ui,-apple-system,sans-serif;max-width:720px;margin:12px auto;"
      "padding:0 12px 40px;background:#f2f4f7;color:#111}"
      "h1{font-size:19px;margin:8px 0 4px}.sub{font-size:12px;color:#555;margin-bottom:10px}"
      ".card{background:#fff;border-radius:12px;padding:14px;margin:12px 0;"
      "box-shadow:0 1px 4px rgba(0,0,0,.08)}"
      "h2{font-size:15px;margin:0 0 8px}button{background:#18181b;color:#fff;border:0;"
      "border-radius:8px;padding:8px 12px;font-size:13px;cursor:pointer;margin:4px 4px 0 0}"
      "button.sec{background:#e4e4e7;color:#111}button:active{opacity:.75}"
      ".scr-wrap{text-align:center;background:#e5e7eb;border-radius:8px;padding:8px}"
      "canvas{max-width:100%;height:auto;background:#fff;border:2px solid #222;border-radius:4px}"
      ".pad{display:grid;grid-template-columns:repeat(3,1fr);gap:6px;max-width:340px;"
      "margin:10px auto 4px}.pad button{margin:0;padding:11px 6px;font-weight:600}"
      ".row{display:flex;gap:6px;flex-wrap:wrap;align-items:center;margin-top:6px}"
      "input[type=text],input[type=password],select{padding:7px 9px;border:1px solid #cbd5e1;"
      "border-radius:6px;font-size:13px;flex:1;min-width:140px}"
      "input[type=file]{width:100%;margin-top:4px}"
      "ul{list-style:none;padding:0;margin:6px 0 0}li{display:flex;justify-content:space-between;"
      "align-items:center;padding:6px 0;border-bottom:1px solid #eee;font-size:13px}"
      "#msg{font-size:13px;color:#047857;margin-top:8px;min-height:18px}"
      "</style></head><body>"
      "<h1>EPDiy-Reader V1 Console</h1>"
      "<div class='sub' id='stat'>Connecting...</div>"
      "<div id='msg'></div>"
      "<div class='card'><h2>1. Live E-Paper Screen Mirror & Remote</h2>"
      "<div class='scr-wrap'><canvas id='cv' width='1072' height='1448'></canvas></div>"
      "<div class='row' style='justify-content:center'>"
      "<button onclick='fetchScreen(true)'>Refresh Mirror</button>"
      "<button class='sec' id='autoBtn' onclick='toggleAuto()'>Auto Sync: ON</button>"
      "<button class='sec' onclick='savePng()'>Save PNG</button></div>"
      "<div class='pad'>"
      "<button class='sec' onclick=\"sendKey('MENU','SHORT')\">MENU</button>"
      "<button onclick=\"sendKey('UP','SHORT')\">UP / Prev</button>"
      "<button class='sec' onclick=\"sendKey('AUX1','SHORT')\">TOC / Grid</button>"
      "<button onclick=\"sendKey('LEFT','SHORT')\">LEFT</button>"
      "<button onclick=\"sendKey('OK','SHORT')\">OK</button>"
      "<button onclick=\"sendKey('RIGHT','SHORT')\">RIGHT</button>"
      "<button class='sec' onclick=\"sendKey('BACK','SHORT')\">BACK</button>"
      "<button onclick=\"sendKey('DOWN','SHORT')\">DOWN / Next</button>"
      "<button class='sec' onclick=\"sendKey('BACK','LONG')\">Full Clear</button></div>"
      "<div class='row' style='justify-content:center'>"
      "<button class='sec' onclick=\"sendKey('OK','LONG')\">OK (Long)</button>"
      "<button class='sec' onclick=\"sendKey('UP','LONG')\">Prev Ch</button>"
      "<button class='sec' onclick=\"sendKey('DOWN','LONG')\">Next Ch</button>"
      "<button class='sec' onclick=\"sendKey('PWR','SHORT')\">Sleep</button></div></div>"
      "<div class='card'><h2>2. Plan A Wi-Fi Setup (Router STA + Auto NTP)</h2>"
      "<div class='row'><button onclick='scanWifi()'>Scan Nearby Wi-Fi</button>"
      "<select id='apList' onchange=\"if(this.value)$('ssid').value=this.value\">"
      "<option value=''>-- Select scanned Wi-Fi --</option></select></div>"
      "<div class='row'><input id='ssid' type='text' placeholder='Wi-Fi SSID'>"
      "<input id='pass' type='password' placeholder='Wi-Fi Password'></div>"
      "<button onclick='saveWifi()'>Save & Connect Router</button></div>"
      "<div class='card'><h2>3. Upload Books / Chinese Fonts / GBK Table</h2>"
      "<div class='sub'>.txt/.md/.epub/.cbz -> /sdcard/ | .rbf -> fonts/ | gbk2uni.bin -> "
      ".reader/</div>"
      "<input id='f' type='file' multiple><br>"
      "<button onclick='up()'>Upload Selected</button>"
      "<button class='sec' onclick='syncTime()'>Sync Phone Clock -> RTC</button></div>"
      "<div class='card'><h2>4. Books on MicroSD</h2><ul id='list'>Loading...</ul></div>"
      "<div class='card'><h2>5. Firmware OTA Update (.bin)</h2>"
      "<input id='fw' type='file' accept='.bin'><br>"
      "<button onclick='ota()'>Flash OTA & Reboot</button></div>"
      "<script>"
      "const $=id=>document.getElementById(id);"
      "let lastSeq=-1,autoOn=true,busy=false;"
      "function say(t){$('msg').textContent=t;}"
      "function renderESCR(buf){"
      "const dv=new DataView(buf),u8=new Uint8Array(buf);"
      "if(u8.length<16||u8[0]!==69||u8[1]!==83||u8[2]!==67||u8[3]!==82)return;"
      "const nw=dv.getUint16(4,true),nh=dv.getUint16(6,true),rot=u8[8];"
      "lastSeq=dv.getUint32(12,true);"
      "const fb=new Uint8Array((nw>>1)*nh);let p=16,o=0;"
      "while(p<u8.length&&o<fb.length){const c=u8[p++];"
      "if(c<=127){const n=c+1;fb.set(u8.subarray(p,p+n),o);p+=n;o+=n;}"
      "else{const n=c-126,v=u8[p++];fb.fill(v,o,Math.min(o+n,fb.length));o+=n;}}"
      "const rw=(rot===1||rot===3)?nh:nw,rh=(rot===1||rot===3)?nw:nh;"
      "const cv=$('cv');if(cv.width!==rw||cv.height!==rh){cv.width=rw;cv.height=rh;}"
      "const ctx=cv.getContext('2d'),im=ctx.createImageData(rw,rh),d=im.data,hb=nw>>1;"
      "for(let y=0;y<rh;y++){for(let x=0;x<rw;x++){"
      "let nx=x,ny=y;"
      "if(rot===1){nx=nw-1-y;ny=x;}else if(rot===2){nx=nw-1-x;ny=nh-1-y;}"
      "else if(rot===3){nx=y;ny=nh-1-x;}"
      "const b=fb[ny*hb+(nx>>1)],g=((nx&1)?(b>>4):(b&15))*17,k=(y*rw+x)<<2;"
      "d[k]=d[k+1]=d[k+2]=g;d[k+3]=255;}}ctx.putImageData(im,0,0);}"
      "async function fetchScreen(force){if(busy)return;busy=true;try{"
      "const r=await fetch('/api/screen/seq');const s=await r.json();"
      "$('stat').textContent=`Seq #${s.seq} | Bat ${s.bat}% (${s.mv}mV) | Temp ${s.temp}C | `"
      "+(s.sta?`STA http://${s.sta}/ | `:'')+(s.ap?`AP http://${s.ap}/`:'')+(s.ntp?' | RTC OK':'');"
      "if(force||s.seq!==lastSeq){const sr=await fetch('/api/screen');"
      "renderESCR(await sr.arrayBuffer());}}catch(e){}busy=false;}"
      "function toggleAuto(){autoOn=!autoOn;$('autoBtn').textContent='Auto Sync: "
      "'+(autoOn?'ON':'OFF');}"
      "function savePng(){const a=document.createElement('a');a.download='epdiy_screen.png';"
      "a.href=$('cv').toDataURL('image/png');a.click();}"
      "async function sendKey(act,press){"
      "await fetch(`/api/key?act=${act}&press=${press}`,{method:'POST'});"
      "setTimeout(()=>fetchScreen(true),280);}"
      "async function scanWifi(){say('Scanning nearby Wi-Fi...');"
      "const r=await fetch('/api/wifi/scan');const a=await r.json();"
      "$('apList').innerHTML='<option value=\"\">-- Select scanned Wi-Fi --</option>'"
      "+a.map(x=>`<option value=\"${x.ssid.replace(/\"/g,'&quot;')}\">${x.ssid} "
      "(${x.rssi}dBm)</option>`).join('');"
      "say(`Found ${a.length} networks`);}"
      "async function saveWifi(){const s=$('ssid').value.trim(),p=$('pass').value;"
      "if(!s){say('Enter SSID first');return;}say('Saving & connecting...');"
      "const r=await "
      "fetch(`/api/wifi/"
      "config?ssid=${encodeURIComponent(s)}&pass=${encodeURIComponent(p)}`,{method:'POST'});"
      "say(await r.text());setTimeout(()=>fetchScreen(true),3500);}"
      "async function loadBooks(){try{const r=await fetch('/api/books');const a=await r.json();"
      "$('list').innerHTML=a.length?a.map(b=>`<li><span>${b.name} "
      "(${Math.ceil(b.size/1024)}KB)</span>"
      "<button class='sec' "
      "onclick=\"delBook('${encodeURIComponent(b.name)}')\">Del</button></"
      "li>`).join(''):'<li>Empty</li>';}catch(e){}}"
      "async function up(){const fs=$('f').files;for(const f of fs){say('Uploading '+f.name+'...');"
      "const r=await fetch('/api/upload?name='+encodeURIComponent(f.name),{method:'POST',body:f});"
      "say(await r.text());}loadBooks();}"
      "async function delBook(n){await fetch('/api/delete?name='+n,{method:'POST'});loadBooks();}"
      "async function syncTime(){const d=new Date();"
      "const "
      "q=`y=${d.getFullYear()}&m=${d.getMonth()+1}&d=${d.getDate()}&H=${d.getHours()}&M=${d."
      "getMinutes()}&S=${d.getSeconds()}&w=${d.getDay()}`;"
      "const r=await fetch('/api/time?'+q,{method:'POST'});say(await r.text());fetchScreen(true);}"
      "async function ota(){const f=$('fw').files[0];if(!f)return;say('Flashing OTA...');"
      "const r=await fetch('/api/ota',{method:'POST',body:f});say(await r.text());}"
      "loadBooks();fetchScreen(true);setInterval(()=>{if(autoOn)fetchScreen(false);},700);"
      "</script></body></html>";

/* ============================================================================
 * Helpers (URL decode, wifi.conf + NVS credentials, SNTP->PCF8563T callback)
 * ============================================================================ */

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static void url_decode_str(const char* src, char* dst, size_t dst_len, bool strip_slashes) {
    size_t w = 0;
    for (size_t i = 0; src[i] != '\0' && w + 1 < dst_len; i++) {
        char ch = src[i];
        if (ch == '+') {
            ch = ' ';
        } else if (ch == '%' && src[i + 1] != '\0' && src[i + 2] != '\0') {
            int hi = hex_nibble(src[i + 1]);
            int lo = hex_nibble(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                ch = (char)((hi << 4) | lo);
                i += 2;
            }
        }
        if (strip_slashes && (ch == '/' || ch == '\\')) {
            continue;
        }
        dst[w++] = ch;
    }
    dst[w] = '\0';
}

static bool sanitize_filename(const char* name) {
    if (name == NULL || name[0] == '\0' || name[0] == '.') {
        return false;
    }
    if (strstr(name, "..") != NULL) {
        return false;
    }
    return true;
}

static void trim_crlf(char* s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static bool load_saved_sta_creds(char* ssid, size_t ssid_len, char* pass, size_t pass_len) {
    ssid[0] = '\0';
    pass[0] = '\0';

    // 1. Check /sdcard/.reader/wifi.conf first (user-editable override on SD)
    if (reader_storage_acquire() == ESP_OK) {
        FILE* fp = fopen(READER_WIFI_CONF_PATH, "r");
        if (fp != NULL) {
            char line[128];
            while (fgets(line, sizeof(line), fp) != NULL) {
                trim_crlf(line);
                if (strncmp(line, "ssid=", 5) == 0) {
                    snprintf(ssid, ssid_len, "%.35s", line + 5);
                } else if (strncmp(line, "pass=", 5) == 0) {
                    snprintf(pass, pass_len, "%.63s", line + 5);
                }
            }
            fclose(fp);
        }
        reader_storage_release();
        if (ssid[0] != '\0') {
            return true;
        }
    }

    // 2. Fallback to NVS credentials (Plan A works even with no MicroSD card!)
    return reader_config_load_wifi(ssid, ssid_len, pass, pass_len);
}

static void save_wifi_conf_to_sd(const char* ssid, const char* pass) {
    if (reader_storage_acquire() != ESP_OK) {
        return;
    }
    FILE* fp = fopen(READER_WIFI_CONF_PATH, "w");
    if (fp != NULL) {
        fprintf(fp, "ssid=%s\npass=%s\n", ssid, pass ? pass : "");
        fclose(fp);
    }
    reader_storage_release();
}

static void sntp_sync_cb(struct timeval* tv) {
    if (tv == NULL) {
        return;
    }
    time_t local_sec = tv->tv_sec + (time_t)CONFIG_READER_NTP_TZ_OFFSET_HOURS * 3600;
    struct tm tm_val = { 0 };
    gmtime_r(&local_sec, &tm_val);
    if (reader_v1_rtc_set_time(&tm_val) == ESP_OK) {
        g_st.ntp_synced = true;
        snprintf(
            g_st.last_action,
            sizeof(g_st.last_action),
            "NTP -> RTC %02d:%02d",
            tm_val.tm_hour,
            tm_val.tm_min
        );
        ESP_LOGI(TAG, "Synced NTP time into U7 PCF8563T RTC");
    }
}

static void start_sntp_if_needed(void) {
    if (g_sntp_started) {
        return;
    }
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
    g_sntp_started = true;
}

/* ============================================================================
 * HTTP Handlers: Live Mirror, Virtual Remote, Plan A Wi-Fi Scan/Setup, Files, OTA
 * ============================================================================ */

static esp_err_t handle_index(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, PORTAL_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_screen_seq(httpd_req_t* req) {
    char buf[192];
    snprintf(
        buf,
        sizeof(buf),
        "{\"seq\":%lu,\"bat\":%d,\"mv\":%d,\"temp\":%d,\"sta\":\"%s\",\"ap\":\"%s\",\"ntp\":%d}",
        (unsigned long)reader_disp_frame_seq(),
        reader_power_get_battery_pct(),
        reader_power_get_battery_mv(),
        reader_disp_last_temp_c(),
        g_st.sta_connected ? g_st.sta_ip : "",
        g_st.ap_active ? g_st.ap_ip : "",
        g_st.ntp_synced ? 1 : 0
    );
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t http_rle_chunk_cb(const uint8_t* data, size_t len, void* ctx) {
    httpd_req_t* req = (httpd_req_t*)ctx;
    return httpd_resp_send_chunk(req, (const char*)data, (ssize_t)len);
}

static esp_err_t handle_screen(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/octet-stream");
    esp_err_t err = reader_disp_stream_rle(http_rle_chunk_cb, req);
    if (err != ESP_OK) {
        return err;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static reader_key_action_t parse_key_action(const char* s) {
    if (strcasecmp(s, "UP") == 0) {
        return RKEY_UP;
    }
    if (strcasecmp(s, "DOWN") == 0) {
        return RKEY_DOWN;
    }
    if (strcasecmp(s, "LEFT") == 0) {
        return RKEY_LEFT;
    }
    if (strcasecmp(s, "RIGHT") == 0) {
        return RKEY_RIGHT;
    }
    if (strcasecmp(s, "OK") == 0) {
        return RKEY_OK;
    }
    if (strcasecmp(s, "BACK") == 0) {
        return RKEY_BACK;
    }
    if (strcasecmp(s, "MENU") == 0) {
        return RKEY_MENU;
    }
    if (strcasecmp(s, "AUX1") == 0) {
        return RKEY_AUX1;
    }
    if (strcasecmp(s, "AUX2") == 0) {
        return RKEY_AUX2;
    }
    if (strcasecmp(s, "PWR") == 0) {
        return RKEY_PWR;
    }
    return RKEY_NONE;
}

static esp_err_t handle_remote_key(httpd_req_t* req) {
    if (g_evt_q == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Queue not bound");
    }
    char query[96] = "";
    char act_s[16] = "";
    char press_s[16] = "SHORT";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK
        || httpd_query_key_value(query, "act", act_s, sizeof(act_s)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?act=");
    }
    (void)httpd_query_key_value(query, "press", press_s, sizeof(press_s));

    reader_key_action_t act = parse_key_action(act_s);
    if (act == RKEY_NONE) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown key");
    }
    reader_key_press_t press = (strcasecmp(press_s, "LONG") == 0) ? RPRESS_LONG : RPRESS_SHORT;

    reader_event_t ev = {
        .type = REVT_KEY,
        .data.key = {
            .action = act,
            .press = press,
            .raw_mask = 0x8000u,  // Marks remote-injected virtual key in diagnostics
        },
    };
    xQueueSend(g_evt_q, &ev, 0);
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t handle_wifi_scan(httpd_req_t* req) {
    wifi_scan_config_t scan_cfg = { 0 };
    scan_cfg.show_hidden = false;
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Wi-Fi scan failed");
    }

    uint16_t ap_num = 16;
    wifi_ap_record_t* recs = (wifi_ap_record_t*)heap_caps_malloc(
        ap_num * sizeof(wifi_ap_record_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (recs == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    if (esp_wifi_scan_get_ap_records(&ap_num, recs) != ESP_OK) {
        ap_num = 0;
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr_chunk(req, "[");
    char item[128];
    int emitted = 0;
    for (uint16_t i = 0; i < ap_num; i++) {
        if (recs[i].ssid[0] == '\0') {
            continue;
        }
        char safe[34];
        size_t w = 0;
        for (size_t k = 0; k < 32 && recs[i].ssid[k] != '\0' && w + 1 < sizeof(safe); k++) {
            char c = (char)recs[i].ssid[k];
            safe[w++] = (c == '"' || c == '\\') ? '_' : c;
        }
        safe[w] = '\0';
        snprintf(
            item,
            sizeof(item),
            "%s{\"ssid\":\"%s\",\"rssi\":%d}",
            emitted > 0 ? "," : "",
            safe,
            (int)recs[i].rssi
        );
        httpd_resp_sendstr_chunk(req, item);
        emitted++;
    }
    heap_caps_free(recs);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

typedef struct {
    char ssid[36];
    char pass[64];
} sta_connect_req_t;

static void sta_reconnect_task(void* arg) {
    sta_connect_req_t* req = (sta_connect_req_t*)arg;
    vTaskDelay(pdMS_TO_TICKS(400));

    wifi_config_t sta_cfg = { 0 };
    snprintf((char*)sta_cfg.sta.ssid, sizeof(sta_cfg.sta.ssid), "%.31s", req->ssid);
    snprintf((char*)sta_cfg.sta.password, sizeof(sta_cfg.sta.password), "%.63s", req->pass);

    g_sta_retries = 0;
    g_st.sta_connected = false;
    snprintf(g_st.sta_ssid, sizeof(g_st.sta_ssid), "%.35s", req->ssid);
    snprintf(g_st.last_action, sizeof(g_st.last_action), "Connecting %.32s...", req->ssid);

    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    esp_wifi_connect();

    free(req);
    vTaskDelete(NULL);
}

static esp_err_t handle_wifi_config(httpd_req_t* req) {
    char query[256] = "";
    char raw_ssid[96] = "";
    char raw_pass[128] = "";
    char ssid[36] = "";
    char pass[64] = "";

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK
        || httpd_query_key_value(query, "ssid", raw_ssid, sizeof(raw_ssid)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?ssid=");
    }
    (void)httpd_query_key_value(query, "pass", raw_pass, sizeof(raw_pass));

    url_decode_str(raw_ssid, ssid, sizeof(ssid), false);
    url_decode_str(raw_pass, pass, sizeof(pass), false);
    if (ssid[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty SSID");
    }

    reader_config_save_wifi(ssid, pass);
    save_wifi_conf_to_sd(ssid, pass);

    sta_connect_req_t* job = (sta_connect_req_t*)calloc(1, sizeof(sta_connect_req_t));
    if (job != NULL) {
        snprintf(job->ssid, sizeof(job->ssid), "%s", ssid);
        snprintf(job->pass, sizeof(job->pass), "%s", pass);
        xTaskCreate(sta_reconnect_task, "wifi_reconn", 3072, job, 4, NULL);
    }

    return httpd_resp_sendstr(
        req, "Wi-Fi saved (NVS + SD). Connecting STA... Refresh in 5s to see router IP."
    );
}

static esp_err_t handle_books(httpd_req_t* req) {
    reader_book_info_t* list = (reader_book_info_t*)heap_caps_malloc(
        32u * sizeof(reader_book_info_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (list == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    int n = reader_storage_scan_books(READER_SD_MOUNT, list, 32);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr_chunk(req, "[");
    char item[192];
    int emitted = 0;
    for (int i = 0; i < n; i++) {
        if (list[i].is_dir) {
            continue;
        }
        char safe_name[READER_NAME_MAX];
        size_t w = 0;
        for (size_t k = 0; list[i].name[k] != '\0' && w + 2 < sizeof(safe_name); k++) {
            char c = list[i].name[k];
            safe_name[w++] = (c == '"' || c == '\\') ? '_' : c;
        }
        safe_name[w] = '\0';
        snprintf(
            item,
            sizeof(item),
            "%s{\"name\":\"%s\",\"size\":%lu}",
            (emitted > 0) ? "," : "",
            safe_name,
            (unsigned long)list[i].file_size
        );
        httpd_resp_sendstr_chunk(req, item);
        emitted++;
    }
    heap_caps_free(list);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t handle_upload(httpd_req_t* req) {
    char query[192] = "";
    char raw_name[128] = "";
    char clean_name[READER_NAME_MAX] = "";

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK
        || httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name=");
    }
    url_decode_str(raw_name, clean_name, sizeof(clean_name), true);
    if (!sanitize_filename(clean_name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    }

    char dst_path[READER_PATH_MAX];
    const char* dot = strrchr(clean_name, '.');
    if (dot != NULL && strcasecmp(dot, ".rbf") == 0) {
        snprintf(dst_path, sizeof(dst_path), "%s/%.95s", READER_FONT_DIR, clean_name);
    } else if (
        strcasecmp(clean_name, "gbk2uni.bin") == 0 || strcasecmp(clean_name, "wifi.conf") == 0
    ) {
        snprintf(dst_path, sizeof(dst_path), "%s/%.95s", READER_SYS_DIR, clean_name);
    } else {
        snprintf(dst_path, sizeof(dst_path), "%s/%.95s", READER_SD_MOUNT, clean_name);
    }

    if (reader_storage_acquire() != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "MicroSD not ready");
    }

    FILE* fp = fopen(dst_path, "wb");
    if (fp == NULL) {
        reader_storage_release();
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot open file on SD");
    }

    uint8_t buf[4096];
    int rem = req->content_len;
    bool ok = true;
    while (rem > 0) {
        int to_read = rem < (int)sizeof(buf) ? rem : (int)sizeof(buf);
        int got = httpd_req_recv(req, (char*)buf, (size_t)to_read);
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ok = false;
            break;
        }
        if (fwrite(buf, 1, (size_t)got, fp) != (size_t)got) {
            ok = false;
            break;
        }
        rem -= got;
    }
    fclose(fp);
    reader_storage_release();

    if (!ok) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload interrupted");
    }

    g_st.upload_count++;
    snprintf(g_st.last_action, sizeof(g_st.last_action), "Uploaded: %.45s", clean_name);
    return httpd_resp_sendstr(req, "Upload OK");
}

static esp_err_t handle_delete(httpd_req_t* req) {
    char query[192] = "";
    char raw_name[128] = "";
    char clean_name[READER_NAME_MAX] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK
        || httpd_query_key_value(query, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ?name=");
    }
    url_decode_str(raw_name, clean_name, sizeof(clean_name), true);
    if (!sanitize_filename(clean_name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    }
    char path[READER_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%.95s", READER_SD_MOUNT, clean_name);
    if (reader_storage_delete_file(path) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Delete failed");
    }
    snprintf(g_st.last_action, sizeof(g_st.last_action), "Deleted: %.45s", clean_name);
    return httpd_resp_sendstr(req, "Deleted");
}

static esp_err_t handle_set_time(httpd_req_t* req) {
    char query[128] = "";
    char v[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing time query");
    }
    struct tm t = { 0 };
    if (httpd_query_key_value(query, "y", v, sizeof(v)) == ESP_OK) {
        t.tm_year = atoi(v) - 1900;
    }
    if (httpd_query_key_value(query, "m", v, sizeof(v)) == ESP_OK) {
        t.tm_mon = atoi(v) - 1;
    }
    if (httpd_query_key_value(query, "d", v, sizeof(v)) == ESP_OK) {
        t.tm_mday = atoi(v);
    }
    if (httpd_query_key_value(query, "H", v, sizeof(v)) == ESP_OK) {
        t.tm_hour = atoi(v);
    }
    if (httpd_query_key_value(query, "M", v, sizeof(v)) == ESP_OK) {
        t.tm_min = atoi(v);
    }
    if (httpd_query_key_value(query, "S", v, sizeof(v)) == ESP_OK) {
        t.tm_sec = atoi(v);
    }
    if (httpd_query_key_value(query, "w", v, sizeof(v)) == ESP_OK) {
        t.tm_wday = atoi(v);
    }

    if (reader_v1_rtc_set_time(&t) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "RTC write failed");
    }
    g_st.ntp_synced = true;
    snprintf(g_st.last_action, sizeof(g_st.last_action), "RTC set %02d:%02d", t.tm_hour, t.tm_min);
    return httpd_resp_sendstr(req, "PCF8563T RTC Updated OK");
}

static void delayed_reboot_task(void* arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
}

static esp_err_t handle_ota(httpd_req_t* req) {
    if (req->content_len <= 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty firmware");
    }
    esp_err_t err = reader_ota_stream_begin((size_t)req->content_len);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin failed");
    }

    uint8_t buf[4096];
    int rem = req->content_len;
    while (rem > 0) {
        int to_read = rem < (int)sizeof(buf) ? rem : (int)sizeof(buf);
        int got = httpd_req_recv(req, (char*)buf, (size_t)to_read);
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            reader_ota_stream_abort();
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA recv error");
        }
        if (reader_ota_stream_write(buf, (size_t)got) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write error");
        }
        rem -= got;
    }

    if (reader_ota_stream_finish() != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA verify failed");
    }

    httpd_resp_sendstr(req, "OTA OK! Rebooting EPDiy-Reader V1...");
    xTaskCreate(delayed_reboot_task, "ota_reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t start_http_server(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 14;

    esp_err_t err = httpd_start(&g_httpd, &cfg);
    if (err != ESP_OK) {
        return err;
    }

    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = handle_index },
        { .uri = "/api/screen/seq", .method = HTTP_GET, .handler = handle_screen_seq },
        { .uri = "/api/screen", .method = HTTP_GET, .handler = handle_screen },
        { .uri = "/api/key", .method = HTTP_POST, .handler = handle_remote_key },
        { .uri = "/api/wifi/scan", .method = HTTP_GET, .handler = handle_wifi_scan },
        { .uri = "/api/wifi/config", .method = HTTP_POST, .handler = handle_wifi_config },
        { .uri = "/api/books", .method = HTTP_GET, .handler = handle_books },
        { .uri = "/api/upload", .method = HTTP_POST, .handler = handle_upload },
        { .uri = "/api/delete", .method = HTTP_POST, .handler = handle_delete },
        { .uri = "/api/time", .method = HTTP_POST, .handler = handle_set_time },
        { .uri = "/api/ota", .method = HTTP_POST, .handler = handle_ota },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(g_httpd, &uris[i]);
    }
    return ESP_OK;
}

/* ============================================================================
 * Wi-Fi APSTA Lifecycle
 * ============================================================================ */

static void wifi_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        g_st.sta_connected = false;
        if (g_sta_retries < 2 && g_st.sta_ssid[0] != '\0') {
            g_sta_retries++;
            esp_wifi_connect();
        } else if (g_wifi_eg != NULL) {
            xEventGroupSetBits(g_wifi_eg, WIFI_BIT_FAILED);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* ev = (ip_event_got_ip_t*)data;
        g_st.sta_connected = true;
        snprintf(g_st.sta_ip, sizeof(g_st.sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        snprintf(g_st.last_action, sizeof(g_st.last_action), "STA IP: %s", g_st.sta_ip);
        if (!g_sntp_started) {
            start_sntp_if_needed();
        }
        if (g_wifi_eg != NULL) {
            xEventGroupSetBits(g_wifi_eg, WIFI_BIT_CONNECTED);
        }
    }
}

void reader_wifi_set_event_queue(QueueHandle_t evt_q) {
    g_evt_q = evt_q;
}

esp_err_t reader_wifi_start(void) {
    if (g_st.active) {
        return ESP_OK;
    }
    memset(&g_st, 0, sizeof(g_st));

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        return err;
    }

    g_wifi_eg = xEventGroupCreate();
    g_ap_netif = esp_netif_create_default_wifi_ap();
    g_sta_netif = esp_netif_create_default_wifi_sta();

    esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, &g_wifi_evt_inst
    );
    esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, &g_ip_evt_inst
    );

    // Always run APSTA so SoftAP (192.168.4.1) + Wi-Fi Scan + STA Router connect work
    // simultaneously
    wifi_config_t ap_cfg = { 0 };
    snprintf((char*)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "%.31s", CONFIG_READER_WIFI_AP_SSID);
    ap_cfg.ap.ssid_len = (uint8_t)strlen((const char*)ap_cfg.ap.ssid);
    snprintf(
        (char*)ap_cfg.ap.password, sizeof(ap_cfg.ap.password), "%.63s", CONFIG_READER_WIFI_AP_PASS
    );
    ap_cfg.ap.max_connection = 2;
    ap_cfg.ap.authmode
        = (strlen(CONFIG_READER_WIFI_AP_PASS) >= 8) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));

    char sta_ssid[36] = "";
    char sta_pass[64] = "";
    bool has_sta = load_saved_sta_creds(sta_ssid, sizeof(sta_ssid), sta_pass, sizeof(sta_pass));
    if (has_sta) {
        wifi_config_t sta_cfg = { 0 };
        snprintf((char*)sta_cfg.sta.ssid, sizeof(sta_cfg.sta.ssid), "%.31s", sta_ssid);
        snprintf((char*)sta_cfg.sta.password, sizeof(sta_cfg.sta.password), "%.63s", sta_pass);
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
        snprintf(g_st.sta_ssid, sizeof(g_st.sta_ssid), "%.35s", sta_ssid);
    }

    ESP_ERROR_CHECK(esp_wifi_start());

    g_st.ap_active = true;
    snprintf(g_st.ap_ssid, sizeof(g_st.ap_ssid), "%.35s", CONFIG_READER_WIFI_AP_SSID);
    snprintf(g_st.ap_pass, sizeof(g_st.ap_pass), "%.35s", CONFIG_READER_WIFI_AP_PASS);
    snprintf(g_st.ap_ip, sizeof(g_st.ap_ip), "192.168.4.1");
    snprintf(g_st.last_action, sizeof(g_st.last_action), "Mirror & Plan-A Portal Ready");

    if (has_sta) {
        g_sta_retries = 0;
        esp_wifi_connect();
        (void)xEventGroupWaitBits(
            g_wifi_eg, WIFI_BIT_CONNECTED | WIFI_BIT_FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(6000)
        );
    }

    err = start_http_server();
    if (err != ESP_OK) {
        reader_wifi_stop();
        return err;
    }

    g_st.active = true;
    ESP_LOGI(
        TAG,
        "Wi-Fi Portal active: AP=http://%s/ STA=%s",
        g_st.ap_ip,
        g_st.sta_connected ? g_st.sta_ip : "(not connected)"
    );
    return ESP_OK;
}

void reader_wifi_stop(void) {
    if (g_httpd != NULL) {
        httpd_stop(g_httpd);
        g_httpd = NULL;
    }
    if (g_sntp_started) {
        esp_sntp_stop();
        g_sntp_started = false;
    }
    if (g_wifi_evt_inst != NULL) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, g_wifi_evt_inst);
        g_wifi_evt_inst = NULL;
    }
    if (g_ip_evt_inst != NULL) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, g_ip_evt_inst);
        g_ip_evt_inst = NULL;
    }
    esp_wifi_stop();
    esp_wifi_deinit();
    if (g_sta_netif != NULL) {
        esp_netif_destroy(g_sta_netif);
        g_sta_netif = NULL;
    }
    if (g_ap_netif != NULL) {
        esp_netif_destroy(g_ap_netif);
        g_ap_netif = NULL;
    }
    if (g_wifi_eg != NULL) {
        vEventGroupDelete(g_wifi_eg);
        g_wifi_eg = NULL;
    }
    g_st.active = false;
    g_st.sta_connected = false;
    g_st.ap_active = false;
    ESP_LOGI(TAG, "Wi-Fi stopped & radio deinitialized");
}

bool reader_wifi_is_active(void) {
    return g_st.active;
}

void reader_wifi_get_status(reader_wifi_status_t* out_status) {
    if (out_status != NULL) {
        *out_status = g_st;
    }
}
