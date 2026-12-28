/**
 * @file reader_wifi.h
 * @brief On-demand Wi-Fi Portal: Plan A Phone Wi-Fi Provisioning (APSTA scan),
 *        Live E-Paper Screen Mirroring (ESCR PackBits RLE), Virtual Remote Control,
 *        Book/Font Upload, Browser/NTP -> PCF8563T RTC Sync, and Web OTA.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READER_WIFI_CONF_PATH "/sdcard/.reader/wifi.conf"

typedef struct {
    bool active;
    bool sta_connected;  // true = connected to home router STA
    bool ap_active;      // true = SoftAP (192.168.4.1) active
    bool ntp_synced;     // true = NTP or browser clock wrote time to PCF8563T RTC
    char sta_ssid[36];
    char sta_ip[20];
    char ap_ssid[36];
    char ap_pass[36];
    char ap_ip[20];
    int upload_count;
    char last_action[64];
} reader_wifi_status_t;

/** Register central FreeRTOS event queue so Phone Web Remote (POST /api/key) can inject keys. */
void reader_wifi_set_event_queue(QueueHandle_t evt_q);

/**
 * Start on-demand Wi-Fi (APSTA) + HTTP portal.
 * Automatically tries saved STA credentials (/sdcard/.reader/wifi.conf or NVS) for router LAN +
 * NTP -> PCF8563T sync, while also providing SoftAP ("EPDiy-Reader-V1" / 192.168.4.1) when STA
 * is unconfigured or unreachable so phone setup & live mirroring always work.
 */
esp_err_t reader_wifi_start(void);

/** Stop HTTP server, SNTP, and deinitialize Wi-Fi radio completely (0mA standby). */
void reader_wifi_stop(void);

bool reader_wifi_is_active(void);
void reader_wifi_get_status(reader_wifi_status_t* out_status);

#ifdef __cplusplus
}
#endif
