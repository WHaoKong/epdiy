/**
 * @file reader_usb_msc.h
 * @brief Native USB-C Mass Storage (U-Disk) mode on ESP32-S3 GPIO19/20 (optional Kconfig feature).
 */

#pragma once

#include <stdbool.h>

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

bool reader_usb_msc_is_compiled_in(void);
bool reader_usb_msc_is_active(void);

/**
 * Unmount local FATFS, borrow raw SDMMC card handle, and expose MicroSD to PC over native USB-C.
 * Returns ESP_ERR_NOT_SUPPORTED if CONFIG_READER_ENABLE_USB_MSC is not enabled.
 */
esp_err_t reader_usb_msc_start(void);

/** Detach USB MSC cleanly and return MicroSD back to lazy FATFS reader_storage control. */
void reader_usb_msc_stop(void);

#ifdef __cplusplus
}
#endif
