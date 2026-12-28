/**
 * @file reader_input.h
 * @brief Interrupt-driven FreeRTOS input service for Plan C buttons, SD_CD, and TP4056 charge IRQ.
 */

#pragma once

#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start the background input task.
 * Dispatches REVT_KEY (short/long/repeat), REVT_SD_CHANGED, and REVT_CHARGE_CHANGED
 * into the provided central event queue.
 */
esp_err_t reader_input_start(QueueHandle_t evt_q);

#ifdef __cplusplus
}
#endif
