/**
 * @file reader_wifi.c
 * @brief On-demand STA/SoftAP Wi-Fi server: Book/Font Upload, Browser/NTP RTC Sync, Web OTA.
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

#include "reader_ota.h"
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
static httpd_handle_t g_httpd = NULL;
static esp_netif_t* g_netif = NULL;
static EventGroupHandle_t g_wifi_eg = NULL;
static esp_event_handler_instance_t g_wifi_evt_inst = NULL;
static esp_event_handler_instance_t g_ip_evt_inst = NULL;
static int g_sta_retries = 0;
static bool g_sntp_started = false;

/* ============================================================================
 * Minimal Responsive Web Portal (Zero External CDN / Offline SoftAP Ready)
 * ============================================================================ */

static const char PORTAL_HTML[]
    = "<!doctype html><html><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>EPDiy-Reader V1</title>"
      "<style>body{font-family:system-ui,sans-serif;max-width:640px;margin:20px auto;padding:0 "
      "16px;"
      "background:#f6f7f9;color:#111}h1{font-size:20px}.card{background:#fff;border-radius:10px;"
      "padding:14px;margin:12px 0;box-shadow:0 1px 4px rgba(0,0,0,.08)}button{background:#111;"
      "color:#fff;border:0;border-radius:6px;padding:8px 14px;cursor:pointer;margin-top:8px}"
      "input[type=file]{width:100%}li{display:flex;justify-content:space-between;padding:6px 0;"
      "border-bottom:1px solid #eee}#msg{font-size:13px;color:#0a6;margin-top:6px}</style></head>"
      "<body><h1>EPDiy-Reader V1 Wireless Tool</h1>"
      "<div class='card'><b>1. Upload Books / Fonts / GBK Table</b><br>"
      "<small>.txt / .md / .epub / .cbz -> /sdcard/ &nbsp;|&nbsp; .rbf -> fonts/ &nbsp;|&nbsp; "
      "gbk2uni.bin -> .reader/</small>"
      "<input id='f' type='file' multiple><br><button onclick='up()'>Upload Selected</button>"
      "<div id='msg'></div></div>"
      "<div class='card'><b>2. Sync Clock -> PCF8563T RTC</b><br>"
      "<button onclick='syncTime()'>Sync Device Clock Now</button></div>"
      "<div class='card'><b>3. Firmware OTA Update (.bin)</b><br>"
      "<input id='fw' type='file' accept='.bin'><br><button onclick='ota()'>Flash & "
      "Reboot</button></div>"
      "<div class='card'><b>4. Books on MicroSD</b><ul id='list'>Loading...</ul></div>"
      "<script>"
      "const $=id=>document.getElementById(id);"
      "async function load(){const r=await fetch('/api/books');const a=await r.json();"
      "$('list').innerHTML=a.length?a.map(b=>`<li><span>${b.name} "
      "(${Math.ceil(b.size/1024)}KB)</span>"
      "<button "
      "onclick=\"del('${encodeURIComponent(b.name)}')\">Del</button></li>`).join(''):'<li>Empty</"
      "li>';}"
      "async function up(){const fs=$('f').files;for(const f of "
      "fs){$('msg').textContent='Uploading '+f.name+'...';"
      "const r=await fetch('/api/upload?name='+encodeURIComponent(f.name),{method:'POST',body:f});"
      "$('msg').textContent=await r.text();}load();}"
      "async function del(n){await fetch('/api/delete?name='+n,{method:'POST'});load();}"
      "async function syncTime(){const d=new Date();"
      "const "
      "q=`y=${d.getFullYear()}&m=${d.getMonth()+1}&d=${d.getDate()}&H=${d.getHours()}&M=${d."
      "getMinutes()}&S=${d.getSeconds()}&w=${d.getDay()}`;"
      "const r=await fetch('/api/time?'+q,{method:'POST'});$('msg').textContent=await r.text();}"
      "async function ota(){const f=$('fw').files[0];if(!f)return;$('msg').textContent='Flashing "
      "OTA...';"
      "const r=await fetch('/api/ota',{method:'POST',body:f});$('msg').textContent=await r.text();}"
      "load();</script></body></html>";

/* ============================================================================
 * Helpers (URL decode, wifi.conf parser, SNTP->PCF8563T callback)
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

static void url_decode_filename(const char* src, char* dst, size_t dst_len) {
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
        // Strictly reject path separators to prevent directory traversal
        if (ch == '/' || ch == '\\') {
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

static bool load_wifi_conf(char* ssid, size_t ssid_len, char* pass, size_t pass_len) {
    ssid[0] = '\0';
    pass[0] = '\0';
    if (reader_storage_acquire() != ESP_OK) {
        return false;
    }
    FILE* fp = fopen(READER_WIFI_CONF_PATH, "r");
    if (fp != NULL) {
        char line[128];
        while (fgets(line, sizeof(line), fp) != NULL) {
            trim_crlf(line);
            if (strncmp(line, "ssid=", 5) == 0) {
                snprintf(ssid, ssid_len, "%.35s", line + 5);
            } else if (strncmp(line, "pass=", 5) == 0) {
                snprintf(pass, pass_len, "%.35s", line + 5);
            }
        }
        fclose(fp);
    }
    reader_storage_release();
    return ssid[0] != '\0';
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

/* ============================================================================
 * HTTP Request Handlers
 * ============================================================================ */

static esp_err_t handle_index(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, PORTAL_HTML, HTTPD_RESP_USE_STRLEN);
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
        // Escape quotes minimally
        char safe_name[READER_NAME_MAX];
        size_t w = 0;
        for (size_t k = 0; list[i].name[k] != '\0' && w + 2 < sizeof(safe_name); k++) {
            char c = list[i].name[k];
            if (c == '"' || c == '\\') {
                safe_name[w++] = '_';
            } else {
                safe_name[w++] = c;
            }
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
    url_decode_filename(raw_name, clean_name, sizeof(clean_name));
    if (!sanitize_filename(clean_name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    }

    char dst_path[READER_PATH_MAX];
    const char* dot = strrchr(clean_name, '.');
    if (dot != NULL && strcasecmp(dot, ".rbf") == 0) {
        snprintf(dst_path, sizeof(dst_path), "%s/%s", READER_FONT_DIR, clean_name);
    } else if (
        strcasecmp(clean_name, "gbk2uni.bin") == 0 || strcasecmp(clean_name, "wifi.conf") == 0
    ) {
        snprintf(dst_path, sizeof(dst_path), "%s/%s", READER_SYS_DIR, clean_name);
    } else {
        snprintf(dst_path, sizeof(dst_path), "%s/%s", READER_SD_MOUNT, clean_name);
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
    url_decode_filename(raw_name, clean_name, sizeof(clean_name));
    if (!sanitize_filename(clean_name)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    }
    char path[READER_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", READER_SD_MOUNT, clean_name);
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
    cfg.max_uri_handlers = 8;

    esp_err_t err = httpd_start(&g_httpd, &cfg);
    if (err != ESP_OK) {
        return err;
    }

    static const httpd_uri_t uris[] = {
        { .uri = "/", .method = HTTP_GET, .handler = handle_index },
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
 * Wi-Fi STA / SoftAP Lifecycle
 * ============================================================================ */

static void wifi_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (g_sta_retries < 3) {
            g_sta_retries++;
            esp_wifi_connect();
        } else if (g_wifi_eg != NULL) {
            xEventGroupSetBits(g_wifi_eg, WIFI_BIT_FAILED);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* ev = (ip_event_got_ip_t*)data;
        snprintf(g_st.ip_str, sizeof(g_st.ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        if (g_wifi_eg != NULL) {
            xEventGroupSetBits(g_wifi_eg, WIFI_BIT_CONNECTED);
        }
    }
}

static esp_err_t start_softap(void) {
    if (g_netif != NULL) {
        esp_netif_destroy(g_netif);
        g_netif = NULL;
    }
    g_netif = esp_netif_create_default_wifi_ap();

    wifi_config_t ap_cfg = { 0 };
    snprintf((char*)ap_cfg.ap.ssid, sizeof(ap_cfg.ap.ssid), "%s", CONFIG_READER_WIFI_AP_SSID);
    ap_cfg.ap.ssid_len = (uint8_t)strlen((const char*)ap_cfg.ap.ssid);
    snprintf(
        (char*)ap_cfg.ap.password, sizeof(ap_cfg.ap.password), "%s", CONFIG_READER_WIFI_AP_PASS
    );
    ap_cfg.ap.max_connection = 2;
    ap_cfg.ap.authmode
        = (strlen(CONFIG_READER_WIFI_AP_PASS) >= 8) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    g_st.is_sta = false;
    snprintf(g_st.ssid, sizeof(g_st.ssid), "%s", CONFIG_READER_WIFI_AP_SSID);
    snprintf(g_st.pass, sizeof(g_st.pass), "%s", CONFIG_READER_WIFI_AP_PASS);
    snprintf(g_st.ip_str, sizeof(g_st.ip_str), "192.168.4.1");
    snprintf(g_st.last_action, sizeof(g_st.last_action), "SoftAP Ready (Connect & Browse)");
    return ESP_OK;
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

    char sta_ssid[36] = "";
    char sta_pass[36] = "";
    bool connected_sta = false;

    if (load_wifi_conf(sta_ssid, sizeof(sta_ssid), sta_pass, sizeof(sta_pass))) {
        g_wifi_eg = xEventGroupCreate();
        g_sta_retries = 0;
        g_netif = esp_netif_create_default_wifi_sta();

        esp_event_handler_instance_register(
            WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, &g_wifi_evt_inst
        );
        esp_event_handler_instance_register(
            IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, &g_ip_evt_inst
        );

        wifi_config_t sta_cfg = { 0 };
        snprintf((char*)sta_cfg.sta.ssid, sizeof(sta_cfg.sta.ssid), "%s", sta_ssid);
        snprintf((char*)sta_cfg.sta.password, sizeof(sta_cfg.sta.password), "%s", sta_pass);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
        ESP_ERROR_CHECK(esp_wifi_start());

        EventBits_t bits = xEventGroupWaitBits(
            g_wifi_eg, WIFI_BIT_CONNECTED | WIFI_BIT_FAILED, pdFALSE, pdFALSE, pdMS_TO_TICKS(10000)
        );
        if ((bits & WIFI_BIT_CONNECTED) != 0) {
            connected_sta = true;
            g_st.is_sta = true;
            snprintf(g_st.ssid, sizeof(g_st.ssid), "%s", sta_ssid);
            snprintf(g_st.last_action, sizeof(g_st.last_action), "STA Connected (NTP syncing)");

            esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "pool.ntp.org");
            esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
            esp_sntp_init();
            g_sntp_started = true;
        } else {
            esp_wifi_stop();
        }
    }

    if (!connected_sta) {
        start_softap();
    }

    err = start_http_server();
    if (err != ESP_OK) {
        reader_wifi_stop();
        return err;
    }

    g_st.active = true;
    ESP_LOGI(
        TAG, "Wi-Fi Transfer active: %s http://%s/", g_st.is_sta ? "STA" : "SoftAP", g_st.ip_str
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
    if (g_netif != NULL) {
        esp_netif_destroy(g_netif);
        g_netif = NULL;
    }
    if (g_wifi_eg != NULL) {
        vEventGroupDelete(g_wifi_eg);
        g_wifi_eg = NULL;
    }
    g_st.active = false;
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
