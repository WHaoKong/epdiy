/**
 * @file reader_power.c
 * @brief Battery OCV estimator (1S Li-Po), idle SD cut-off, and Deep Sleep orchestrator.
 */

#include "reader_power.h"

#include <esp_log.h>
#include <esp_timer.h>

#include "reader_config.h"
#include "reader_storage.h"
#include "reader_types.h"

static const char* TAG = "reader_pwr";

typedef struct {
    int mv;
    int pct;
} ocv_point_t;

// Standard 1S Li-Po open-circuit discharge curve (under light e-reader load)
static const ocv_point_t LIPO_OCV[] = {
    { 3300, 0 },  { 3450, 5 },  { 3580, 10 }, { 3660, 20 }, { 3710, 30 }, { 3750, 40 },
    { 3790, 50 }, { 3840, 60 }, { 3910, 70 }, { 3980, 80 }, { 4070, 90 }, { 4160, 100 },
};

static int g_filtered_mv = -1;
static int64_t g_last_activity_us = 0;
static int64_t g_last_bat_sample_us = 0;
static bool g_low_bat_notified = false;

static int mv_to_percent(int mv) {
    if (mv <= 0) {
        return 0;
    }
    const size_t n = sizeof(LIPO_OCV) / sizeof(LIPO_OCV[0]);
    if (mv <= LIPO_OCV[0].mv) {
        return 0;
    }
    if (mv >= LIPO_OCV[n - 1].mv) {
        return 100;
    }
    for (size_t i = 1; i < n; i++) {
        if (mv <= LIPO_OCV[i].mv) {
            int dm = LIPO_OCV[i].mv - LIPO_OCV[i - 1].mv;
            int dp = LIPO_OCV[i].pct - LIPO_OCV[i - 1].pct;
            return LIPO_OCV[i - 1].pct + ((mv - LIPO_OCV[i - 1].mv) * dp) / dm;
        }
    }
    return 100;
}

static void sample_battery_now(void) {
    int mv = reader_v1_read_battery_mv();
    if (mv <= 0) {
        return;
    }
    if (g_filtered_mv < 0) {
        g_filtered_mv = mv;
    } else {
        // 25% new + 75% previous smooths out EPD refresh voltage sag
        g_filtered_mv = (g_filtered_mv * 3 + mv) / 4;
    }
    g_last_bat_sample_us = esp_timer_get_time();
}

void reader_power_init(void) {
    g_filtered_mv = -1;
    g_low_bat_notified = false;
    g_last_activity_us = esp_timer_get_time();
    sample_battery_now();
}

void reader_power_notify_activity(void) {
    g_last_activity_us = esp_timer_get_time();
}

void reader_power_poll(QueueHandle_t evt_q, bool sd_currently_mounted) {
    int64_t now = esp_timer_get_time();

    // Sample battery every 15 seconds (never during active EPD HV boost)
    if (now - g_last_bat_sample_us >= 15LL * 1000000LL) {
        sample_battery_now();
    }

    // 1. Low battery protection (ignore < 2000mV when powered by USB with no battery attached)
    reader_v1_charge_state_t chrg = reader_v1_get_charge_state();
    if (!g_low_bat_notified && chrg == READER_CHARGE_NONE && g_filtered_mv >= 2000
        && g_filtered_mv <= READER_LOW_BAT_CUTOFF_MV) {
        g_low_bat_notified = true;
        if (evt_q != NULL) {
            reader_event_t ev = {
                .type = REVT_BATTERY_LOW,
                .data.battery_mv = g_filtered_mv,
            };
            xQueueSend(evt_q, &ev, 0);
        }
    } else if (chrg != READER_CHARGE_NONE || g_filtered_mv > READER_LOW_BAT_CUTOFF_MV + 100) {
        g_low_bat_notified = false;
    }

    // 2. Idle MicroSD power cut-off (saves 1..15mA TF card idle drain!)
    int64_t idle_ms = (now - g_last_activity_us) / 1000LL;
    if (sd_currently_mounted && idle_ms >= READER_IDLE_SD_OFF_MS) {
        if (evt_q != NULL) {
            reader_event_t ev = { .type = REVT_IDLE_SD_OFF };
            xQueueSend(evt_q, &ev, 0);
        }
    }

    // 3. Auto Deep Sleep timer
    uint8_t sleep_min = reader_config_get()->auto_sleep_min;
    if (sleep_min > 0 && idle_ms >= (int64_t)sleep_min * 60LL * 1000LL) {
        if (evt_q != NULL) {
            reader_event_t ev = { .type = REVT_AUTO_SLEEP };
            xQueueSend(evt_q, &ev, 0);
        }
    }
}

int reader_power_get_battery_mv(void) {
    if (g_filtered_mv < 0) {
        sample_battery_now();
    }
    return g_filtered_mv;
}

int reader_power_get_battery_pct(void) {
    return mv_to_percent(reader_power_get_battery_mv());
}

reader_v1_charge_state_t reader_power_get_charge_state(void) {
    return reader_v1_get_charge_state();
}

void reader_power_enter_deep_sleep(bool wake_on_rtc) {
    ESP_LOGI(TAG, "Entering Reader V1 Deep Sleep (wake_on_rtc=%d)", wake_on_rtc);
    reader_config_flush_resume_to_nvs();
    reader_storage_force_unmount();
    reader_v1_enter_deep_sleep(wake_on_rtc);
}
