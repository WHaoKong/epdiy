/**
 * @file reader_storage.h
 * @brief Lazy, ref-counted MicroSD 4-bit SDMMC + Q2 PMOS power-gating storage service.
 *
 * Design rule: No module may hold an open FILE* across UI idle waits.
 * Wrap every SD access with reader_storage_acquire() / reader_storage_release()
 * so idle power-down (Q2 OFF -> 0uA TF drain) and future USB MSC handoff work cleanly.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>
#include <sdmmc_cmd.h>

#include "reader_types.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t reader_storage_init(void);

/**
 * Ensure MicroSD is powered (Q2 ON) and mounted at /sdcard, incrementing active ref-count.
 * Automatically falls back from 40MHz to 20MHz if 40MHz fails on 2-layer PCBs.
 */
esp_err_t reader_storage_acquire(void);

/** Decrement active ref-count after closing all FILE* handles. */
void reader_storage_release(void);

/** Unmount FATFS and cut 3.3V_SD via Q2 when ref-count == 0. */
void reader_storage_power_down_if_idle(void);

/** Unconditionally unmount FATFS and cut 3.3V_SD (for hot-removal, sleep, or USB MSC). */
void reader_storage_force_unmount(void);

/**
 * Borrow raw SDMMC card handle (FATFS unmounted, Q2 ON) for exclusive TinyUSB MSC access.
 * Caller MUST call reader_storage_return_sdmmc_card() when USB MSC mode exits.
 */
esp_err_t reader_storage_borrow_sdmmc_card(sdmmc_card_t** out_card);
void reader_storage_return_sdmmc_card(void);

/** Delete a file on MicroSD (wraps acquire/release safely). */
esp_err_t reader_storage_delete_file(const char* path);

bool reader_storage_is_mounted(void);

/** Query cached card metadata from the most recent successful mount. */
bool reader_storage_get_card_info(
    char* name_out, size_t name_len, uint32_t* capacity_mb_out, int* freq_khz_out
);

/**
 * Scan directory for supported e-books (.txt, .epub, .cbz, .pdf), skipping dotfiles/.reader.
 * Internally handles acquire/release. Returns number of books found.
 */
int reader_storage_scan_books(const char* dir_path, reader_book_info_t* out_list, int max_books);

#ifdef __cplusplus
}
#endif
