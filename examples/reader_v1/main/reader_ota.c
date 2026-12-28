/**
 * @file reader_ota.c
 * @brief Dual-partition OTA update service (MicroSD file + HTTP streaming).
 */

#include "reader_ota.h"

#include <stdio.h>
#include <sys/stat.h>

#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>

#include "reader_storage.h"

static const char* TAG = "reader_ota";

static esp_ota_handle_t g_ota_handle = 0;
static const esp_partition_t* g_update_part = NULL;
static bool g_ota_active = false;
static size_t g_ota_written = 0;

void reader_ota_confirm_running_app(void) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running == NULL) {
        return;
    }
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK
        && state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "Confirming new OTA image on partition '%s'", running->label);
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

bool reader_ota_sd_file_exists(uint32_t* out_size) {
    if (out_size != NULL) {
        *out_size = 0;
    }
    if (reader_storage_acquire() != ESP_OK) {
        return false;
    }
    struct stat st;
    bool ok = (stat(READER_SD_OTA_PATH, &st) == 0 && st.st_size > 0);
    if (ok && out_size != NULL) {
        *out_size = (uint32_t)st.st_size;
    }
    reader_storage_release();
    return ok;
}

esp_err_t reader_ota_stream_begin(size_t image_size) {
    if (g_ota_active) {
        reader_ota_stream_abort();
    }

    g_update_part = esp_ota_get_next_update_partition(NULL);
    if (g_update_part == NULL) {
        ESP_LOGE(TAG, "No inactive OTA partition found (check partitions.csv)");
        return ESP_ERR_NOT_FOUND;
    }
    if (image_size > 0 && image_size > g_update_part->size) {
        ESP_LOGE(
            TAG,
            "Image (%u B) exceeds partition '%s' (%lu B)",
            (unsigned)image_size,
            g_update_part->label,
            (unsigned long)g_update_part->size
        );
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = esp_ota_begin(
        g_update_part, image_size > 0 ? image_size : OTA_WITH_SEQUENTIAL_WRITES, &g_ota_handle
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        g_update_part = NULL;
        return err;
    }

    g_ota_active = true;
    g_ota_written = 0;
    ESP_LOGI(
        TAG,
        "OTA started -> partition '%s' (offset 0x%lx)",
        g_update_part->label,
        (unsigned long)g_update_part->address
    );
    return ESP_OK;
}

esp_err_t reader_ota_stream_write(const void* data, size_t len) {
    if (!g_ota_active || data == NULL || len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_ota_write(g_ota_handle, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(
            TAG, "esp_ota_write failed at %u B: %s", (unsigned)g_ota_written, esp_err_to_name(err)
        );
        reader_ota_stream_abort();
        return err;
    }
    g_ota_written += len;
    return ESP_OK;
}

esp_err_t reader_ota_stream_finish(void) {
    if (!g_ota_active) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = esp_ota_end(g_ota_handle);
    g_ota_active = false;
    g_ota_handle = 0;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end validation failed: %s", esp_err_to_name(err));
        g_update_part = NULL;
        return err;
    }

    err = esp_ota_set_boot_partition(g_update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        g_update_part = NULL;
        return err;
    }

    ESP_LOGI(
        TAG,
        "OTA complete (%u bytes) -> next boot '%s'",
        (unsigned)g_ota_written,
        g_update_part->label
    );
    g_update_part = NULL;
    return ESP_OK;
}

void reader_ota_stream_abort(void) {
    if (g_ota_active) {
        esp_ota_abort(g_ota_handle);
        g_ota_active = false;
        g_ota_handle = 0;
        g_update_part = NULL;
        g_ota_written = 0;
    }
}

esp_err_t reader_ota_from_sdcard(void) {
    if (reader_storage_acquire() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    struct stat st;
    if (stat(READER_SD_OTA_PATH, &st) != 0 || st.st_size <= 0) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }

    FILE* fp = fopen(READER_SD_OTA_PATH, "rb");
    if (fp == NULL) {
        reader_storage_release();
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t err = reader_ota_stream_begin((size_t)st.st_size);
    if (err != ESP_OK) {
        fclose(fp);
        reader_storage_release();
        return err;
    }

    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        err = reader_ota_stream_write(buf, n);
        if (err != ESP_OK) {
            fclose(fp);
            reader_storage_release();
            return err;
        }
    }
    fclose(fp);

    err = reader_ota_stream_finish();
    if (err == ESP_OK) {
        remove(READER_SD_OTA_BAK_PATH);
        rename(READER_SD_OTA_PATH, READER_SD_OTA_BAK_PATH);
    }
    reader_storage_release();
    return err;
}
