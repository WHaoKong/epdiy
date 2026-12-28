/**
 * @file reader_config.c
 * @brief NVS-backed settings, 16-book LRU progress store, and RTC deep-sleep resume state.
 */

#include "reader_config.h"

#include <stdio.h>
#include <string.h>

#include <esp_attr.h>
#include <esp_log.h>
#include <nvs.h>
#include <nvs_flash.h>

static const char* TAG = "reader_cfg";
static const char* NVS_NS = "reader_v1";

#define CFG_BLOB_VERSION 2
#define RTC_RESUME_MAGIC 0x52445231u

typedef struct {
    uint32_t version;
    reader_settings_t settings;
} cfg_blob_t;

typedef struct {
    uint32_t seq_counter;
    reader_book_progress_t slots[READER_PROGRESS_SLOTS];
} progress_table_t;

typedef struct {
    uint32_t magic;
    reader_resume_state_t state;
} rtc_resume_t;

static reader_settings_t g_settings;
static progress_table_t g_progress;
static reader_resume_state_t g_resume;
static bool g_nvs_ready = false;

static RTC_DATA_ATTR rtc_resume_t g_rtc_resume;

static void load_default_settings(reader_settings_t* s) {
    memset(s, 0, sizeof(*s));
    s->vcom_mv = 1600;
    s->font_size = 32;
    s->line_spacing_pct = 145;
    s->margin_px = 40;
    s->full_refresh_every = 6;
    s->auto_sleep_min = 10;
    s->led_feedback = 1;
    s->rotation = EPD_ROT_PORTRAIT;
    s->indent_para = 1;
    s->sd_highspeed = 1;
    s->shelf_grid_mode = 1;
}

static void clamp_settings(reader_settings_t* s) {
    if (s->vcom_mv < READER_VCOM_MIN_MV || s->vcom_mv > READER_VCOM_MAX_MV) {
        s->vcom_mv = 1600;
    }
    if (s->font_size < 20 || s->font_size > 64) {
        s->font_size = 32;
    }
    if (s->line_spacing_pct < 110 || s->line_spacing_pct > 200) {
        s->line_spacing_pct = 145;
    }
    if (s->margin_px < 16 || s->margin_px > 96) {
        s->margin_px = 40;
    }
    if (s->full_refresh_every < 1 || s->full_refresh_every > 20) {
        s->full_refresh_every = 6;
    }
    if (s->auto_sleep_min > 60) {
        s->auto_sleep_min = 10;
    }
    if (s->rotation != EPD_ROT_PORTRAIT && s->rotation != EPD_ROT_INVERTED_PORTRAIT) {
        s->rotation = EPD_ROT_PORTRAIT;
    }
}

esp_err_t reader_config_init(void) {
    load_default_settings(&g_settings);
    memset(&g_progress, 0, sizeof(g_progress));
    memset(&g_resume, 0, sizeof(g_resume));

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS partition due to format change");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return err;
    }
    g_nvs_ready = true;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        cfg_blob_t blob;
        size_t sz = sizeof(blob);
        if (nvs_get_blob(h, "settings", &blob, &sz) == ESP_OK && sz == sizeof(blob)
            && blob.version == CFG_BLOB_VERSION) {
            g_settings = blob.settings;
            clamp_settings(&g_settings);
        }

        sz = sizeof(g_progress);
        if (nvs_get_blob(h, "progress", &g_progress, &sz) != ESP_OK || sz != sizeof(g_progress)) {
            memset(&g_progress, 0, sizeof(g_progress));
        }

        sz = sizeof(g_resume);
        if (nvs_get_blob(h, "resume", &g_resume, &sz) != ESP_OK || sz != sizeof(g_resume)) {
            memset(&g_resume, 0, sizeof(g_resume));
        }
        nvs_close(h);
    }

    // RTC memory survives Deep Sleep and is newer than NVS if magic matches
    if (g_rtc_resume.magic == RTC_RESUME_MAGIC) {
        g_resume = g_rtc_resume.state;
        g_resume.last_book_path[READER_PATH_MAX - 1] = '\0';
    } else {
        g_rtc_resume.magic = RTC_RESUME_MAGIC;
        g_rtc_resume.state = g_resume;
    }

    ESP_LOGI(
        TAG,
        "Config loaded: VCOM=%dmV font=%dpx full_ref=%d sleep=%dmin",
        g_settings.vcom_mv,
        g_settings.font_size,
        g_settings.full_refresh_every,
        g_settings.auto_sleep_min
    );
    return ESP_OK;
}

const reader_settings_t* reader_config_get(void) {
    return &g_settings;
}

reader_settings_t* reader_config_mut(void) {
    return &g_settings;
}

esp_err_t reader_config_save(void) {
    clamp_settings(&g_settings);
    if (!g_nvs_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    cfg_blob_t blob = {
        .version = CFG_BLOB_VERSION,
        .settings = g_settings,
    };
    err = nvs_set_blob(h, "settings", &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

esp_err_t reader_config_save_progress(
    const char* book_path, uint32_t byte_offset, uint32_t page_index, uint32_t total_pages
) {
    if (book_path == NULL || book_path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t hash = reader_fnv1a64(book_path);
    int target = -1;
    int oldest = 0;
    uint32_t oldest_seq = UINT32_MAX;

    for (int i = 0; i < READER_PROGRESS_SLOTS; i++) {
        if (g_progress.slots[i].path_hash == hash) {
            target = i;
            break;
        }
        if (g_progress.slots[i].path_hash == 0 && target < 0) {
            target = i;
        }
        if (g_progress.slots[i].last_read_seq < oldest_seq) {
            oldest_seq = g_progress.slots[i].last_read_seq;
            oldest = i;
        }
    }
    if (target < 0) {
        target = oldest;
    }

    g_progress.seq_counter++;
    g_progress.slots[target].path_hash = hash;
    g_progress.slots[target].byte_offset = byte_offset;
    g_progress.slots[target].page_index = page_index;
    g_progress.slots[target].total_pages = total_pages;
    g_progress.slots[target].last_read_seq = g_progress.seq_counter;

    if (!g_nvs_ready) {
        return ESP_OK;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, "progress", &g_progress, sizeof(g_progress));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

bool reader_config_load_progress(const char* book_path, reader_book_progress_t* out_progress) {
    if (book_path == NULL || out_progress == NULL) {
        return false;
    }
    uint64_t hash = reader_fnv1a64(book_path);
    for (int i = 0; i < READER_PROGRESS_SLOTS; i++) {
        if (g_progress.slots[i].path_hash == hash) {
            *out_progress = g_progress.slots[i];
            return true;
        }
    }
    memset(out_progress, 0, sizeof(*out_progress));
    return false;
}

const reader_resume_state_t* reader_config_get_resume(void) {
    return &g_resume;
}

void reader_config_set_resume(
    bool active_reading, const char* book_path, uint32_t byte_offset, uint32_t page_index
) {
    g_resume.active_reading = active_reading;
    if (book_path != NULL) {
        snprintf(g_resume.last_book_path, sizeof(g_resume.last_book_path), "%s", book_path);
    } else if (!active_reading) {
        g_resume.last_book_path[0] = '\0';
    }
    g_resume.last_offset = byte_offset;
    g_resume.last_page = page_index;

    g_rtc_resume.magic = RTC_RESUME_MAGIC;
    g_rtc_resume.state = g_resume;
}

esp_err_t reader_config_flush_resume_to_nvs(void) {
    if (!g_nvs_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, "resume", &g_resume, sizeof(g_resume));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

typedef struct {
    char ssid[36];
    char pass[64];
} nvs_wifi_cred_t;

esp_err_t reader_config_save_wifi(const char* ssid, const char* pass) {
    if (!g_nvs_ready || ssid == NULL || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_wifi_cred_t cred;
    memset(&cred, 0, sizeof(cred));
    snprintf(cred.ssid, sizeof(cred.ssid), "%.35s", ssid);
    if (pass != NULL) {
        snprintf(cred.pass, sizeof(cred.pass), "%.63s", pass);
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, "wifi_cred", &cred, sizeof(cred));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

bool reader_config_load_wifi(char* ssid_out, size_t ssid_len, char* pass_out, size_t pass_len) {
    if (ssid_out == NULL || ssid_len == 0) {
        return false;
    }
    ssid_out[0] = '\0';
    if (pass_out != NULL && pass_len > 0) {
        pass_out[0] = '\0';
    }
    if (!g_nvs_ready) {
        return false;
    }

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    nvs_wifi_cred_t cred;
    size_t sz = sizeof(cred);
    bool ok
        = (nvs_get_blob(h, "wifi_cred", &cred, &sz) == ESP_OK && sz == sizeof(cred)
           && cred.ssid[0] != '\0');
    nvs_close(h);

    if (ok) {
        snprintf(ssid_out, ssid_len, "%s", cred.ssid);
        if (pass_out != NULL && pass_len > 0) {
            snprintf(pass_out, pass_len, "%s", cred.pass);
        }
    }
    return ok;
}
