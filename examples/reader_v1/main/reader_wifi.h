/**
 * @file reader_wifi.h
 * @brief On-demand Wi-Fi Book Transfer, Browser/NTP -> PCF8563T RTC Sync, and Web OTA server.
 *
 * Radio remains completely OFF during normal reading; only initialized when user opens
 * Wi-Fi Transfer mode and cleanly deinitialized on exit to preserve battery life.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READER_WIFI_CONF_PATH "/sdcard/.reader/wifi.conf"

typedef struct {
    bool active;
    bool is_sta;      // true = connected to router STA, false = fallback SoftAP
    bool ntp_synced;  // true = NTP or browser clock wrote time to PCF8563T RTC
    char ssid[36];
    char pass[36];
    char ip_str[20];
    int upload_count;
    char last_action[64];
} reader_wifi_status_t;

/**
 * Start on-demand Wi-Fi + HTTP server.
 * Tries STA from /sdcard/.reader/wifi.conf (10s timeout) with auto SNTP->PCF8563T sync,
 * otherwise automatically starts SoftAP ("EPDiy-Reader-V1" / "12345678" / 192.168.4.1).
 */
esp_err_t reader_wifi_start(void);

/** Stop HTTP server, SNTP, and deinitialize Wi-Fi radio completely. */
void reader_wifi_stop(void);

bool reader_wifi_is_active(void);
void reader_wifi_get_status(reader_wifi_status_t* out_status);

#ifdef __cplusplus
}
#endif
