/**
 * @file reader_power.h
 * @brief Battery OCV percentage estimator, idle SD power-off timer, and 3-tier sleep manager.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include <reader_v1_board.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READER_IDLE_SD_OFF_MS 3000
#define READER_LOW_BAT_CUTOFF_MV 3350

void reader_power_init(void);

/** Reset inactivity timers whenever a button or SD event occurs. */
void reader_power_notify_activity(void);

/**
 * Sample battery voltage (with EMA smoothing), check idle SD power-off and
 * auto deep-sleep timeouts, and enqueue power events when triggered.
 */
void reader_power_poll(QueueHandle_t evt_q, bool sd_currently_mounted);

int reader_power_get_battery_mv(void);
int reader_power_get_battery_pct(void);
reader_v1_charge_state_t reader_power_get_charge_state(void);

/** Persist state, cut SD & EPD power, and enter ESP32-S3 Deep Sleep (no return). */
void reader_power_enter_deep_sleep(bool wake_on_rtc);

#ifdef __cplusplus
}
#endif
