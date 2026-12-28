/**
 * @file reader_input.c
 * @brief Interrupt-driven Plan C button state machine (short / long / repeat + SD & charge events).
 */

#include "reader_input.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/task.h>

#include <reader_v1_board.h>

#include "reader_types.h"

static const char* TAG = "reader_inp";

#define DEBOUNCE_MS 25
#define LONG_PRESS_US 650000LL
#define REPEAT_START_US 1000000LL
#define REPEAT_PERIOD_US 220000LL

static QueueHandle_t g_evt_q = NULL;

static reader_key_action_t mask_to_primary_action(uint16_t mask) {
    if (mask & READER_BTN_PWR) {
        return RKEY_PWR;
    }
    if (mask & READER_BTN_OK) {
        return RKEY_OK;
    }
    if (mask & READER_BTN_BACK) {
        return RKEY_BACK;
    }
    if (mask & READER_BTN_MENU) {
        return RKEY_MENU;
    }
    if (mask & READER_BTN_UP) {
        return RKEY_UP;
    }
    if (mask & READER_BTN_DOWN) {
        return RKEY_DOWN;
    }
    if (mask & READER_BTN_LEFT) {
        return RKEY_LEFT;
    }
    if (mask & READER_BTN_RIGHT) {
        return RKEY_RIGHT;
    }
    if (mask & READER_BTN_AUX1) {
        return RKEY_AUX1;
    }
    if (mask & READER_BTN_AUX2) {
        return RKEY_AUX2;
    }
    return RKEY_NONE;
}

static bool is_repeatable_key(reader_key_action_t act) {
    return act == RKEY_UP || act == RKEY_DOWN || act == RKEY_LEFT || act == RKEY_RIGHT;
}

static void emit_key(reader_key_action_t act, reader_key_press_t press, uint16_t raw) {
    if (g_evt_q == NULL || act == RKEY_NONE) {
        return;
    }
    reader_event_t ev = {
        .type = REVT_KEY,
        .data.key = {
            .action = act,
            .press = press,
            .raw_mask = raw,
        },
    };
    xQueueSend(g_evt_q, &ev, 0);
}

static void reader_input_task(void* arg) {
    (void)arg;
    bool prev_sd = reader_v1_sd_is_inserted();
    reader_v1_charge_state_t prev_chrg = reader_v1_get_charge_state();

    // Clear any latched U13 state on startup
    (void)reader_v1_read_buttons();

    uint16_t held_mask = 0;
    reader_key_action_t held_action = RKEY_NONE;
    int64_t press_start_us = 0;
    int64_t last_repeat_us = 0;
    bool long_fired = false;

    while (true) {
        if (held_mask == 0) {
            // Sleep zero-CPU waiting for GPIO21 (PWR) or GPIO47 (U13 ~INT) edge
            reader_v1_wait_input_event(2000);
            vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        // 1. Check SD_CD hot-plug
        bool cur_sd = reader_v1_sd_is_inserted();
        if (cur_sd != prev_sd) {
            prev_sd = cur_sd;
            reader_event_t ev = {
                .type = REVT_SD_CHANGED,
                .data.sd_inserted = cur_sd,
            };
            xQueueSend(g_evt_q, &ev, 0);
        }

        // 2. Check TP4056 charging status change
        reader_v1_charge_state_t cur_chrg = reader_v1_get_charge_state();
        if (cur_chrg != prev_chrg) {
            prev_chrg = cur_chrg;
            reader_event_t ev = {
                .type = REVT_CHARGE_CHANGED,
                .data.charge_state = cur_chrg,
            };
            xQueueSend(g_evt_q, &ev, 0);
        }

        // 3. Process Plan C buttons (DNP pads remain pulled high -> 0)
        uint16_t cur_mask = reader_v1_read_buttons();
        int64_t now = esp_timer_get_time();

        if (held_mask == 0 && cur_mask != 0) {
            held_mask = cur_mask;
            held_action = mask_to_primary_action(cur_mask);
            press_start_us = now;
            last_repeat_us = now;
            long_fired = false;
        } else if (held_mask != 0) {
            if (cur_mask == 0) {
                if (!long_fired) {
                    emit_key(held_action, RPRESS_SHORT, held_mask);
                }
                held_mask = 0;
                held_action = RKEY_NONE;
                long_fired = false;
            } else {
                // Accumulate combo bits if a second key is pressed simultaneously
                held_mask |= cur_mask;
                int64_t elapsed = now - press_start_us;
                if (!long_fired && elapsed >= LONG_PRESS_US) {
                    long_fired = true;
                    last_repeat_us = now;
                    emit_key(held_action, RPRESS_LONG, held_mask);
                } else if (
                    long_fired && is_repeatable_key(held_action) && elapsed >= REPEAT_START_US
                    && (now - last_repeat_us) >= REPEAT_PERIOD_US
                ) {
                    last_repeat_us = now;
                    emit_key(held_action, RPRESS_REPEAT, held_mask);
                }
            }
        }
    }
}

esp_err_t reader_input_start(QueueHandle_t evt_q) {
    if (evt_q == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    g_evt_q = evt_q;
    BaseType_t ok
        = xTaskCreatePinnedToCore(reader_input_task, "reader_input", 3072, NULL, 5, NULL, 0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start reader_input task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
