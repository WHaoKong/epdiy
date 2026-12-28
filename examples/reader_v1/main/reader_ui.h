/**
 * @file reader_ui.h
 * @brief Multi-view E-Reader UI state machine (Bookshelf, Reader, TOC, Menu, Diagnostics, Sleep).
 */

#pragma once

#include <stdbool.h>

#include <esp_err.h>

#include "reader_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize UI state, scan bookshelf, and optionally resume last open book after Deep Sleep. */
esp_err_t reader_ui_init(void);

/** Process a central system/key/SD/power event and update the display when needed. */
void reader_ui_handle_event(const reader_event_t* ev);

/** Draw minimalist Deep Sleep screen and flush with GC16 before cutting power. */
void reader_ui_show_sleep_screen(const char* reason);

#ifdef __cplusplus
}
#endif
