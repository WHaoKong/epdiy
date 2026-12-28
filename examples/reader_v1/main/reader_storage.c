/**
 * @file reader_storage.c
 * @brief Ref-counted MicroSD 4-bit SDMMC manager with Q2 PMOS power gating and 40->20MHz fallback.
 */

#include "reader_storage.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include <driver/sdmmc_host.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <sdmmc_cmd.h>

#include <reader_v1_board.h>

#include "reader_config.h"

static const char* TAG = "reader_stor";

static SemaphoreHandle_t g_mutex = NULL;
static sdmmc_card_t* g_card = NULL;
static bool g_mounted = false;
static bool g_borrowed = false;
static sdmmc_card_t* g_raw_card = NULL;
static int g_ref_count = 0;

static bool g_card_info_valid = false;
static char g_card_name[16] = "";
static uint32_t g_card_mb = 0;
static int g_card_freq_khz = 0;

static void ensure_sys_dirs(void) {
    mkdir(READER_SYS_DIR, 0775);
    mkdir(READER_FONT_DIR, 0775);
    mkdir(READER_COVER_DIR, 0775);
    mkdir(READER_IDX_DIR, 0775);
}

static esp_err_t try_mount_at_freq(int freq_khz) {
    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 6,
        .allocation_unit_size = 16 * 1024,
    };

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = freq_khz;

    sdmmc_slot_config_t slot_cfg = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_cfg.width = 4;
    slot_cfg.clk = READER_V1_PIN_SD_CLK;
    slot_cfg.cmd = READER_V1_PIN_SD_CMD;
    slot_cfg.d0 = READER_V1_PIN_SD_D0;
    slot_cfg.d1 = READER_V1_PIN_SD_D1;
    slot_cfg.d2 = READER_V1_PIN_SD_D2;
    slot_cfg.d3 = READER_V1_PIN_SD_D3;
    // External 47k pull-ups (R_SD0..R_SD4) are tied to 3.3V_SD; keep internal pull-ups disabled
    slot_cfg.flags = 0;

    return esp_vfs_fat_sdmmc_mount(READER_SD_MOUNT, &host, &slot_cfg, &mount_cfg, &g_card);
}

static esp_err_t mount_locked(void) {
    if (g_borrowed) {
        return ESP_ERR_INVALID_STATE;
    }
    if (g_mounted) {
        return ESP_OK;
    }
    if (!reader_v1_sd_is_inserted()) {
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = reader_v1_sd_power(true);
    if (err != ESP_OK) {
        return err;
    }

    int target_freq = reader_config_get()->sd_highspeed ? SDMMC_FREQ_HIGHSPEED : SDMMC_FREQ_DEFAULT;
    err = try_mount_at_freq(target_freq);
    if (err != ESP_OK && target_freq > SDMMC_FREQ_DEFAULT) {
        ESP_LOGW(
            TAG,
            "SDMMC %dkHz mount failed (%s); falling back to 20MHz",
            target_freq,
            esp_err_to_name(err)
        );
        target_freq = SDMMC_FREQ_DEFAULT;
        err = try_mount_at_freq(target_freq);
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC mount failed: %s", esp_err_to_name(err));
        reader_v1_sd_power(false);
        return err;
    }

    g_mounted = true;
    g_card_info_valid = true;
    snprintf(g_card_name, sizeof(g_card_name), "%.7s", g_card->cid.name);
    g_card_mb = (uint32_t)(((uint64_t)g_card->csd.capacity * (uint64_t)g_card->csd.sector_size)
                           / (1024ULL * 1024ULL));
    g_card_freq_khz = target_freq;
    ensure_sys_dirs();

    ESP_LOGI(
        TAG, "SD mounted: %s (%lu MB @ %d kHz)", g_card_name, (unsigned long)g_card_mb, target_freq
    );
    return ESP_OK;
}

static void unmount_locked(void) {
    if (g_mounted) {
        esp_vfs_fat_sdcard_unmount(READER_SD_MOUNT, g_card);
        g_card = NULL;
        g_mounted = false;
    }
    reader_v1_sd_power(false);
}

esp_err_t reader_storage_init(void) {
    if (g_mutex == NULL) {
        g_mutex = xSemaphoreCreateMutex();
        if (g_mutex == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

esp_err_t reader_storage_acquire(void) {
    if (g_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    esp_err_t err = mount_locked();
    if (err == ESP_OK) {
        g_ref_count++;
    }
    xSemaphoreGive(g_mutex);
    return err;
}

void reader_storage_release(void) {
    if (g_mutex == NULL) {
        return;
    }
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    if (g_ref_count > 0) {
        g_ref_count--;
    }
    xSemaphoreGive(g_mutex);
}

void reader_storage_power_down_if_idle(void) {
    if (g_mutex == NULL) {
        return;
    }
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    if (g_mounted && g_ref_count == 0) {
        ESP_LOGI(TAG, "SD idle timeout -> unmounting and cutting 3.3V_SD via Q2");
        unmount_locked();
    }
    xSemaphoreGive(g_mutex);
}

void reader_storage_force_unmount(void) {
    if (g_mutex == NULL) {
        return;
    }
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    g_ref_count = 0;
    unmount_locked();
    xSemaphoreGive(g_mutex);
}

esp_err_t reader_storage_borrow_sdmmc_card(sdmmc_card_t** out_card) {
    if (out_card == NULL || g_mutex == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_card = NULL;

    xSemaphoreTake(g_mutex, portMAX_DELAY);
    if (g_borrowed) {
        *out_card = g_raw_card;
        xSemaphoreGive(g_mutex);
        return ESP_OK;
    }
    if (!reader_v1_sd_is_inserted()) {
        xSemaphoreGive(g_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    // Release FATFS cleanly before claiming raw SDMMC controller for USB MSC
    g_ref_count = 0;
    unmount_locked();

    esp_err_t err = reader_v1_sd_power(true);
    if (err != ESP_OK) {
        xSemaphoreGive(g_mutex);
        return err;
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz
        = reader_config_get()->sd_highspeed ? SDMMC_FREQ_HIGHSPEED : SDMMC_FREQ_DEFAULT;

    sdmmc_slot_config_t slot_cfg = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_cfg.width = 4;
    slot_cfg.clk = READER_V1_PIN_SD_CLK;
    slot_cfg.cmd = READER_V1_PIN_SD_CMD;
    slot_cfg.d0 = READER_V1_PIN_SD_D0;
    slot_cfg.d1 = READER_V1_PIN_SD_D1;
    slot_cfg.d2 = READER_V1_PIN_SD_D2;
    slot_cfg.d3 = READER_V1_PIN_SD_D3;
    slot_cfg.flags = 0;

    err = sdmmc_host_init();
    if (err == ESP_OK) {
        err = sdmmc_host_init_slot(host.slot, &slot_cfg);
    }
    sdmmc_card_t* card = NULL;
    if (err == ESP_OK) {
        card = (sdmmc_card_t*)calloc(1, sizeof(sdmmc_card_t));
        if (card == NULL) {
            err = ESP_ERR_NO_MEM;
        } else {
            err = sdmmc_card_init(&host, card);
            if (err != ESP_OK && host.max_freq_khz > SDMMC_FREQ_DEFAULT) {
                host.max_freq_khz = SDMMC_FREQ_DEFAULT;
                err = sdmmc_card_init(&host, card);
            }
        }
    }

    if (err != ESP_OK) {
        free(card);
        sdmmc_host_deinit();
        reader_v1_sd_power(false);
        xSemaphoreGive(g_mutex);
        return err;
    }

    g_raw_card = card;
    g_borrowed = true;
    *out_card = card;
    xSemaphoreGive(g_mutex);
    return ESP_OK;
}

void reader_storage_return_sdmmc_card(void) {
    if (g_mutex == NULL) {
        return;
    }
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    if (g_borrowed) {
        free(g_raw_card);
        g_raw_card = NULL;
        sdmmc_host_deinit();
        reader_v1_sd_power(false);
        g_borrowed = false;
    }
    xSemaphoreGive(g_mutex);
}

esp_err_t reader_storage_delete_file(const char* path) {
    if (path == NULL || path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (reader_storage_acquire() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    int rc = remove(path);
    reader_storage_release();
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

bool reader_storage_is_mounted(void) {
    return g_mounted;
}

bool reader_storage_get_card_info(
    char* name_out, size_t name_len, uint32_t* capacity_mb_out, int* freq_khz_out
) {
    if (!g_card_info_valid) {
        return false;
    }
    if (name_out != NULL && name_len > 0) {
        snprintf(name_out, name_len, "%s", g_card_name);
    }
    if (capacity_mb_out != NULL) {
        *capacity_mb_out = g_card_mb;
    }
    if (freq_khz_out != NULL) {
        *freq_khz_out = g_card_freq_khz;
    }
    return true;
}

static bool classify_book(const char* name, reader_book_format_t* out_fmt) {
    const char* dot = strrchr(name, '.');
    if (dot == NULL) {
        return false;
    }
    if (strcasecmp(dot, ".txt") == 0) {
        *out_fmt = RBOOK_TXT;
        return true;
    }
    if (strcasecmp(dot, ".md") == 0 || strcasecmp(dot, ".markdown") == 0) {
        *out_fmt = RBOOK_MD;
        return true;
    }
    if (strcasecmp(dot, ".epub") == 0) {
        *out_fmt = RBOOK_EPUB;
        return true;
    }
    if (strcasecmp(dot, ".cbz") == 0) {
        *out_fmt = RBOOK_CBZ;
        return true;
    }
    if (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0
        || strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".bmp") == 0) {
        *out_fmt = RBOOK_IMG;
        return true;
    }
    if (strcasecmp(dot, ".pdf") == 0) {
        *out_fmt = RBOOK_PDF;
        return true;
    }
    return false;
}

static int compare_books(const void* a, const void* b) {
    const reader_book_info_t* ba = (const reader_book_info_t*)a;
    const reader_book_info_t* bb = (const reader_book_info_t*)b;
    if (ba->is_dir != bb->is_dir) {
        return ba->is_dir ? -1 : 1;  // Subdirectories always listed first
    }
    return strcasecmp(ba->name, bb->name);
}

int reader_storage_scan_books(const char* dir_path, reader_book_info_t* out_list, int max_books) {
    if (dir_path == NULL || out_list == NULL || max_books <= 0) {
        return 0;
    }
    if (reader_storage_acquire() != ESP_OK) {
        return 0;
    }

    int count = 0;
    DIR* dir = opendir(dir_path);
    if (dir != NULL) {
        struct dirent* ent;
        while ((ent = readdir(dir)) != NULL && count < max_books) {
            if (ent->d_name[0] == '.') {
                continue;
            }

            char full_path[READER_PATH_MAX];
            if (strlen(dir_path) + 1u + strlen(ent->d_name) >= sizeof(full_path)) {
                continue;
            }
            snprintf(full_path, sizeof(full_path), "%.120s/%.70s", dir_path, ent->d_name);

            struct stat st;
            if (stat(full_path, &st) != 0) {
                continue;
            }

            if (S_ISDIR(st.st_mode)) {
                reader_book_info_t* b = &out_list[count++];
                memset(b, 0, sizeof(*b));
                snprintf(b->name, sizeof(b->name), "%.95s", ent->d_name);
                snprintf(b->path, sizeof(b->path), "%s", full_path);
                b->format = RBOOK_DIR;
                b->is_dir = true;
                continue;
            }

            reader_book_format_t fmt = RBOOK_TXT;
            if (!classify_book(ent->d_name, &fmt)) {
                continue;
            }
            reader_book_info_t* b = &out_list[count++];
            memset(b, 0, sizeof(*b));
            snprintf(b->name, sizeof(b->name), "%.95s", ent->d_name);
            snprintf(b->path, sizeof(b->path), "%s", full_path);
            b->format = fmt;
            b->is_dir = false;
            b->file_size = (uint32_t)st.st_size;
        }
        closedir(dir);
    }

    reader_storage_release();

    if (count > 1) {
        qsort(out_list, (size_t)count, sizeof(reader_book_info_t), compare_books);
    }
    return count;
}
