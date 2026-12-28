/**
 * @file reader_usb_msc.c
 * @brief Optional TinyUSB MSC U-Disk bridge over native ESP32-S3 USB-C (GPIO19/20).
 */

#include "reader_usb_msc.h"

#include <esp_log.h>
#include <sdkconfig.h>

#include "reader_storage.h"

#ifdef CONFIG_READER_ENABLE_USB_MSC
#include <tinyusb.h>
#include <tusb_msc_storage.h>
#endif

static const char* TAG = "reader_usb";
static bool g_usb_active = false;

bool reader_usb_msc_is_compiled_in(void) {
#ifdef CONFIG_READER_ENABLE_USB_MSC
    return true;
#else
    return false;
#endif
}

bool reader_usb_msc_is_active(void) {
    return g_usb_active;
}

esp_err_t reader_usb_msc_start(void) {
#ifndef CONFIG_READER_ENABLE_USB_MSC
    ESP_LOGW(TAG, "USB MSC disabled; enable CONFIG_READER_ENABLE_USB_MSC + espressif/esp_tinyusb");
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (g_usb_active) {
        return ESP_OK;
    }

    sdmmc_card_t* card = NULL;
    esp_err_t err = reader_storage_borrow_sdmmc_card(&card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot borrow MicroSD for USB MSC: %s", esp_err_to_name(err));
        return err;
    }

    const tinyusb_msc_sdmmc_config_t msc_cfg = {
        .card = card,
        .callback_mount_changed = NULL,
        .callback_premount_changed = NULL,
    };
    err = tinyusb_msc_storage_init_sdmmc(&msc_cfg);
    if (err != ESP_OK) {
        reader_storage_return_sdmmc_card();
        return err;
    }

    const tinyusb_config_t tusb_cfg = {
        .device_descriptor = NULL,
        .string_descriptor = NULL,
        .external_phy = false,
    };
    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        tinyusb_msc_storage_deinit();
        reader_storage_return_sdmmc_card();
        return err;
    }

    g_usb_active = true;
    ESP_LOGI(TAG, "Native USB-C U-Disk MSC active on GPIO19/20");
    return ESP_OK;
#endif
}

void reader_usb_msc_stop(void) {
#ifdef CONFIG_READER_ENABLE_USB_MSC
    if (!g_usb_active) {
        return;
    }
    tinyusb_driver_uninstall();
    tinyusb_msc_storage_deinit();
    reader_storage_return_sdmmc_card();
    g_usb_active = false;
    ESP_LOGI(TAG, "Native USB-C U-Disk MSC stopped; SD returned to reader");
#endif
}
