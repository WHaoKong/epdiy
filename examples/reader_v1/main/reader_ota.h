/**
 * @file reader_ota.h
 * @brief Dual-slot OTA firmware updater supporting both MicroSD (/sdcard/.reader/firmware.bin)
 *        and streaming HTTP uploads from the Wi-Fi Web interface.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READER_SD_OTA_PATH "/sdcard/.reader/firmware.bin"
#define READER_SD_OTA_BAK_PATH "/sdcard/.reader/firmware.bak"

/** Mark currently running OTA slot as valid so bootloader cancels automatic rollback. */
void reader_ota_confirm_running_app(void);

/** Check whether /sdcard/.reader/firmware.bin exists (wraps storage acquire/release). */
bool reader_ota_sd_file_exists(uint32_t* out_size);

/**
 * Flash /sdcard/.reader/firmware.bin into the inactive ota_0/ota_1 partition.
 * Renames firmware.bin -> firmware.bak on success. Caller should reboot via esp_restart().
 */
esp_err_t reader_ota_from_sdcard(void);

/** Streaming OTA helpers used by HTTP POST /api/ota in reader_wifi.c. */
esp_err_t reader_ota_stream_begin(size_t image_size);
esp_err_t reader_ota_stream_write(const void* data, size_t len);
esp_err_t reader_ota_stream_finish(void);
void reader_ota_stream_abort(void);

#ifdef __cplusplus
}
#endif
