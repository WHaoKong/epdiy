/**
 * @file epd_board_reader_v1.c
 * @brief Board definition and peripheral driver for EPDiy-Reader V1
 *        (ESP32-S3-N16R8 + 34-pin ED060KC1/KD1 + Dual PCA9535 + SDMMC 4-bit + PCF8563T).
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "epd_board.h"
#include "epdiy.h"
#include "reader_v1_board.h"

#include "../output_common/render_method.h"
#include "../output_lcd/lcd_driver.h"
#include "epd_board_i2c.h"
#include "pca9555.h"
#include "tps65185.h"

#include <driver/gpio.h>
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_idf_version.h>
#include <esp_log.h>
#include <esp_sleep.h>
#include <sdkconfig.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

static const char* TAG = "reader_v1";

// Allow compiling the component cleanly when targeting classic ESP32 (CI builds)
#ifndef CONFIG_IDF_TARGET_ESP32S3
#define GPIO_NUM_40 (-1)
#define GPIO_NUM_41 (-1)
#define GPIO_NUM_42 (-1)
#define GPIO_NUM_43 (-1)
#define GPIO_NUM_44 (-1)
#define GPIO_NUM_45 (-1)
#define GPIO_NUM_46 (-1)
#define GPIO_NUM_47 (-1)
#define GPIO_NUM_48 (-1)
#endif

/* ============================================================================
 * U2 (PCA9535PW #1 @ 0x20) — EPD & TPS651851 Control (100% V7 Port 1 compatible)
 * ============================================================================ */
#define U2_PIN_OE (PCA_PIN_PC10 >> 8)
#define U2_PIN_MODE (PCA_PIN_PC11 >> 8)
#define U2_PIN_PWRUP (PCA_PIN_PC13 >> 8)
#define U2_PIN_VCOM_CTRL (PCA_PIN_PC14 >> 8)
#define U2_PIN_WAKEUP (PCA_PIN_PC15 >> 8)
#define U2_PIN_PWRGOOD (PCA_PIN_PC16 >> 8)
#define U2_PIN_INT (PCA_PIN_PC17 >> 8)

/* ============================================================================
 * U13 (PCA9535PW #2 @ 0x21) — Plan C Buttons, SD Power/CD, Charge, EXT_IO
 * ============================================================================ */
// Port 0 (all inputs: IO0_0..IO0_7 -> BTN_UP..BTN_AUX1)
#define U13_P0_CONFIG_ALL_INPUT 0xFFu

// Port 1 bit masks
#define U13_P1_BTN_AUX2 (1u << 0)   // IN  (active-low, optional DNP)
#define U13_P1_SD_CD (1u << 1)      // IN  (active-low: 0 = card inserted)
#define U13_P1_CHRG_DET (1u << 2)   // IN  (active-low: 0 = charging)
#define U13_P1_STDBY_DET (1u << 3)  // IN  (active-low: 0 = charge complete)
#define U13_P1_SD_PWR_EN (1u << 4)  // OUT (active-low: 0 = 3.3V_SD ON, 1 = OFF)
#define U13_P1_EXT_IO (1u << 5)     // I/O (2x6 header Pin 8; default OUT=0 to prevent float)
#define U13_P1_SPARE6 (1u << 6)     // OUT (0, unused)
#define U13_P1_SPARE7 (1u << 7)     // OUT (0, unused)

#define U13_P1_BASE_INPUT_MASK (U13_P1_BTN_AUX2 | U13_P1_SD_CD | U13_P1_CHRG_DET | U13_P1_STDBY_DET)

/* PCF8563T RTC Registers */
#define PCF8563_REG_CTRL1 0x00
#define PCF8563_REG_CTRL2 0x01
#define PCF8563_REG_SEC 0x02

static const int I2C_TIMEOUT_MS = 1000;

typedef struct {
    epd_board_i2c_context_t i2c;
    bool pwrup;
    bool vcom_ctrl;
    bool wakeup;
    uint8_t u2_port0_dir;
    uint8_t u2_port0_val;
} reader_epd_state_t;

typedef struct {
    bool initialized;
    i2c_master_bus_handle_t bus;
    i2c_master_dev_handle_t pca_ui;  // U13 @ 0x21
    i2c_master_dev_handle_t rtc;     // U7  @ 0x51
    uint8_t u13_p1_dir;
    uint8_t u13_p1_out;
    SemaphoreHandle_t input_sem;
    adc_oneshot_unit_handle_t adc_handle;
    adc_cali_handle_t adc_cali;
    bool adc_cali_ok;
} reader_periph_state_t;

#ifdef CONFIG_IDF_TARGET_ESP32S3
static const epd_board_i2c_bus_config_t board_i2c_config = {
    .port = READER_V1_I2C_PORT,
    .sda_io_num = READER_V1_I2C_SDA,
    .scl_io_num = READER_V1_I2C_SCL,
    .bus_speed_hz = READER_V1_I2C_SPEED_HZ,
};
#endif

// Default VCOM in mV (absolute value). Always override via epd_set_vcom()
// to match the VCOM voltage printed on your specific ED060KC1/ED060KD1 flex cable!
static int vcom_mv = 1600;

static reader_epd_state_t epd_state = { 0 };
static reader_periph_state_t periph = { 0 };

#ifdef CONFIG_IDF_TARGET_ESP32S3
static volatile bool u2_interrupt_flag = false;

// Strictly 8-bit data bus (D0..D7); D8..D15 set to GPIO_NUM_NC so LCD driver
// never touches MicroSD (GPIO9..14), BTN_PWR (GPIO21), or U13_nINT (GPIO47).
static const lcd_bus_config_t reader_lcd_config = {
    .clock = READER_V1_PIN_EPD_XCL,
    .ckv = READER_V1_PIN_EPD_CKV,
    .leh = READER_V1_PIN_EPD_LEH,
    .start_pulse = READER_V1_PIN_EPD_XSTL,
    .stv = READER_V1_PIN_EPD_STV,
    .data[0] = READER_V1_PIN_EPD_D0,
    .data[1] = READER_V1_PIN_EPD_D1,
    .data[2] = READER_V1_PIN_EPD_D2,
    .data[3] = READER_V1_PIN_EPD_D3,
    .data[4] = READER_V1_PIN_EPD_D4,
    .data[5] = READER_V1_PIN_EPD_D5,
    .data[6] = READER_V1_PIN_EPD_D6,
    .data[7] = READER_V1_PIN_EPD_D7,
    .data[8] = GPIO_NUM_NC,
    .data[9] = GPIO_NUM_NC,
    .data[10] = GPIO_NUM_NC,
    .data[11] = GPIO_NUM_NC,
    .data[12] = GPIO_NUM_NC,
    .data[13] = GPIO_NUM_NC,
    .data[14] = GPIO_NUM_NC,
    .data[15] = GPIO_NUM_NC,
};

static esp_err_t ensure_gpio_isr_service(void) {
    esp_err_t err = gpio_install_isr_service(ESP_INTR_FLAG_EDGE);
    if (err == ESP_ERR_INVALID_STATE) {
        return ESP_OK;
    }
    return err;
}

static void IRAM_ATTR u2_interrupt_handler(void* arg) {
    (void)arg;
    u2_interrupt_flag = true;
}

static void IRAM_ATTR input_interrupt_handler(void* arg) {
    (void)arg;
    if (periph.input_sem != NULL) {
        BaseType_t hp_task_woken = pdFALSE;
        xSemaphoreGiveFromISR(periph.input_sem, &hp_task_woken);
        if (hp_task_woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}
#endif

/* ============================================================================
 * EpdBoardDefinition Implementation (epd_board_reader_v1)
 * ============================================================================ */

static void reader_epd_init(uint32_t epd_row_width, const EpdInitConfig* init_config) {
    (void)epd_row_width;
#ifdef CONFIG_IDF_TARGET_ESP32S3
    gpio_hold_dis(READER_V1_PIN_EPD_XCL);

    ESP_ERROR_CHECK(epd_board_i2c_init(&epd_state.i2c, &board_i2c_config, init_config, true, true));
    epd_state.pwrup = false;
    epd_state.vcom_ctrl = false;
    epd_state.wakeup = false;
    epd_state.u2_port0_dir = 0x00;  // All U2 Port 0 outputs (prevent floating CMOS inputs!)
    epd_state.u2_port0_val = 0x00;

    // Configure U2 Port 0 safely as output=0 so unused pins never float or trigger GPIO38
    ESP_ERROR_CHECK(pca9555_set_value(epd_state.i2c.pca, epd_state.u2_port0_val, 0));
    ESP_ERROR_CHECK(pca9555_set_config(epd_state.i2c.pca, epd_state.u2_port0_dir, 0));

    // Configure U2 Port 1: all EPD/TPS lines output except PWR_GOOD and TPS_nINT
    ESP_ERROR_CHECK(pca9555_set_value(epd_state.i2c.pca, 0x00, 1));
    ESP_ERROR_CHECK(pca9555_set_config(epd_state.i2c.pca, U2_PIN_PWRGOOD | U2_PIN_INT, 1));
    // Clear any latched U2 interrupt
    (void)pca9555_read_input(epd_state.i2c.pca, 0);
    (void)pca9555_read_input(epd_state.i2c.pca, 1);

    gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << READER_V1_PIN_U2_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,  // External R33 (10k) present
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&int_cfg));
    ESP_ERROR_CHECK(ensure_gpio_isr_service());
    ESP_ERROR_CHECK(gpio_isr_handler_add(
        READER_V1_PIN_U2_INT, u2_interrupt_handler, (void*)(intptr_t)READER_V1_PIN_U2_INT
    ));

    const EpdDisplay_t* display = epd_get_display();
    if (display->bus_width > 8) {
        ESP_LOGE(
            TAG, "Reader V1 only supports 8-bit 34-pin displays (got %d-bit)", display->bus_width
        );
    }

    LcdEpdConfig_t config = {
        .pixel_clock = (size_t)display->bus_speed * 1000 * 1000,
        .ckv_high_time = 60,
        .line_front_porch = 4,
        .le_high_time = 4,
        .bus_width = display->bus_width,
        .bus = reader_lcd_config,
    };
    epd_lcd_init(&config, display->width, display->height);
#else
    (void)init_config;
    ESP_LOGE(TAG, "epd_board_reader_v1 requires ESP32-S3 target");
#endif
}

static void reader_epd_deinit(void) {
#ifdef CONFIG_IDF_TARGET_ESP32S3
    epd_lcd_deinit();

    if (epd_state.i2c.pca != NULL) {
        ESP_ERROR_CHECK(pca9555_set_config(
            epd_state.i2c.pca, U2_PIN_PWRGOOD | U2_PIN_INT | U2_PIN_VCOM_CTRL | U2_PIN_PWRUP, 1
        ));

        int tries = 0;
        while (!((pca9555_read_input(epd_state.i2c.pca, 1) & 0xC0) == 0x80)) {
            if (tries >= 50) {
                ESP_LOGE(TAG, "Timed out waiting for TPS651851 shutdown!");
                break;
            }
            tries++;
            vTaskDelay(1);
        }

        // Clear delayed TPS651851 shutdown interrupt before sleep
        vTaskDelay(pdMS_TO_TICKS(50));
        (void)pca9555_read_input(epd_state.i2c.pca, 0);
        (void)pca9555_read_input(epd_state.i2c.pca, 1);
    }

    // Only remove our own ISR handler; do NOT uninstall global ISR service
    // so application button interrupts on GPIO47 / GPIO21 remain intact.
    gpio_isr_handler_remove(READER_V1_PIN_U2_INT);

    epd_board_i2c_deinit(&epd_state.i2c);
#endif
}

static void reader_epd_set_ctrl(epd_ctrl_state_t* state, const epd_ctrl_state_t* const mask) {
    if (epd_state.i2c.pca == NULL) {
        return;
    }
    uint8_t value = 0x00;
    if (mask->ep_output_enable || mask->ep_mode || mask->ep_stv) {
        if (state->ep_output_enable) {
            value |= U2_PIN_OE;
        }
        if (state->ep_mode) {
            value |= U2_PIN_MODE;
        }
        if (epd_state.pwrup) {
            value |= U2_PIN_PWRUP;
        }
        if (epd_state.vcom_ctrl) {
            value |= U2_PIN_VCOM_CTRL;
        }
        if (epd_state.wakeup) {
            value |= U2_PIN_WAKEUP;
        }
        ESP_ERROR_CHECK(pca9555_set_value(epd_state.i2c.pca, value, 1));
    }
}

static void reader_epd_poweron(epd_ctrl_state_t* state) {
    if (epd_state.i2c.pca == NULL || epd_state.i2c.tps == NULL) {
        return;
    }
#ifdef CONFIG_IDF_TARGET_ESP32S3
    u2_interrupt_flag = false;
#endif
    epd_ctrl_state_t mask = {
        .ep_output_enable = true,
        .ep_mode = true,
        .ep_stv = true,
    };
    state->ep_stv = true;
    state->ep_mode = false;
    state->ep_output_enable = true;
    epd_state.wakeup = true;
    reader_epd_set_ctrl(state, &mask);

    const EpdDisplay_t* display = epd_get_display();
    if (display->display_type & DISPLAY_UPSEQ_MC2) {
        vTaskDelay(3);
        tps_set_upseq_carta1300();
    }

    epd_state.pwrup = true;
    reader_epd_set_ctrl(state, &mask);
    epd_state.vcom_ctrl = true;
    reader_epd_set_ctrl(state, &mask);

    vTaskDelay(1);

    int tries = 0;
    while (!(pca9555_read_input(epd_state.i2c.pca, 1) & U2_PIN_PWRGOOD)) {
        if (tries >= 500) {
#ifdef CONFIG_IDF_TARGET_ESP32S3
            bool had_irq = u2_interrupt_flag;
#else
            bool had_irq = false;
#endif
            ESP_LOGE(
                TAG,
                "Timeout waiting for TPS651851 PWR_GOOD (irq=%d)! INT1=0x%02X INT2=0x%02X",
                had_irq,
                tps_read_register(epd_state.i2c.tps, TPS_REG_INT1),
                tps_read_register(epd_state.i2c.tps, TPS_REG_INT2)
            );
            return;
        }
        tries++;
        vTaskDelay(1);
    }

    ESP_ERROR_CHECK(tps_write_register(epd_state.i2c.tps, TPS_REG_ENABLE, 0x3F));
    tps_set_vcom(epd_state.i2c.tps, (unsigned)vcom_mv);

    state->ep_sth = true;
    mask = (const epd_ctrl_state_t){
        .ep_sth = true,
    };
    reader_epd_set_ctrl(state, &mask);

    tries = 0;
    while (!((tps_read_register(epd_state.i2c.tps, TPS_REG_PG) & 0xFA) == 0xFA)) {
        if (tries >= 500) {
            ESP_LOGE(
                TAG,
                "TPS651851 power rails failed! PG=0x%02X",
                tps_read_register(epd_state.i2c.tps, TPS_REG_PG)
            );
            return;
        }
        tries++;
        vTaskDelay(1);
    }
}

static void reader_epd_measure_vcom(epd_ctrl_state_t* state) {
    if (epd_state.i2c.pca == NULL || epd_state.i2c.tps == NULL) {
        return;
    }
    epd_ctrl_state_t mask = {
        .ep_output_enable = true,
        .ep_mode = true,
        .ep_stv = true,
    };
    state->ep_stv = true;
    state->ep_mode = false;
    state->ep_output_enable = true;
    epd_state.wakeup = true;
    reader_epd_set_ctrl(state, &mask);
    epd_state.pwrup = true;
    reader_epd_set_ctrl(state, &mask);

    vTaskDelay(1);
    state->ep_sth = true;
    mask = (const epd_ctrl_state_t){
        .ep_sth = true,
    };
    reader_epd_set_ctrl(state, &mask);

    int tries = 0;
    while (!(pca9555_read_input(epd_state.i2c.pca, 1) & U2_PIN_PWRGOOD)) {
        if (tries >= 500) {
            ESP_LOGE(TAG, "Timeout waiting for PWR_GOOD during VCOM measure");
            return;
        }
        tries++;
        vTaskDelay(1);
    }

    tries = 0;
    while (!((tps_read_register(epd_state.i2c.tps, TPS_REG_PG) & 0xFA) == 0xFA)) {
        if (tries >= 500) {
            ESP_LOGE(
                TAG,
                "Power enable failed during VCOM measure! PG=0x%02X",
                tps_read_register(epd_state.i2c.tps, TPS_REG_PG)
            );
            return;
        }
        tries++;
        vTaskDelay(1);
    }
}

static void reader_epd_poweroff(epd_ctrl_state_t* state) {
    if (epd_state.i2c.pca == NULL) {
        return;
    }
    epd_ctrl_state_t mask = {
        .ep_stv = true,
        .ep_output_enable = true,
        .ep_mode = true,
    };
    epd_state.vcom_ctrl = false;
    epd_state.pwrup = false;
    state->ep_stv = false;
    state->ep_output_enable = false;
    state->ep_mode = false;
    reader_epd_set_ctrl(state, &mask);
    vTaskDelay(1);
    epd_state.wakeup = false;
    reader_epd_set_ctrl(state, &mask);
}

static float reader_epd_ambient_temperature(void) {
    if (epd_state.i2c.tps == NULL || !epd_state.wakeup) {
        return 25.0f;
    }
    // Reads real on-board TH1 (10k/3380K NTC) via TPS651851 (only when awake)
    return (float)tps_read_thermistor(epd_state.i2c.tps);
}

static void reader_epd_set_vcom(int value) {
    vcom_mv = value;
}

static esp_err_t reader_u2_gpio_set_dir(int pin, bool make_input) {
    if (pin < 0 || pin > 7 || epd_state.i2c.pca == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t bit = (uint8_t)(1u << pin);
    if (make_input) {
        epd_state.u2_port0_dir |= bit;
    } else {
        epd_state.u2_port0_dir &= (uint8_t)(~bit);
    }
    return pca9555_set_config(epd_state.i2c.pca, epd_state.u2_port0_dir, 0);
}

static bool reader_u2_gpio_read(int pin) {
    if (pin < 0 || pin > 7 || epd_state.i2c.pca == NULL) {
        return false;
    }
    return ((pca9555_read_input(epd_state.i2c.pca, 0) >> pin) & 1u) != 0;
}

static esp_err_t reader_u2_gpio_write(int pin, bool value) {
    if (pin < 0 || pin > 7 || epd_state.i2c.pca == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t bit = (uint8_t)(1u << pin);
    if (value) {
        epd_state.u2_port0_val |= bit;
    } else {
        epd_state.u2_port0_val &= (uint8_t)(~bit);
    }
    return pca9555_set_value(epd_state.i2c.pca, epd_state.u2_port0_val, 0);
}

const EpdBoardDefinition epd_board_reader_v1 = {
    .init = reader_epd_init,
    .deinit = reader_epd_deinit,
    .set_ctrl = reader_epd_set_ctrl,
    .poweron = reader_epd_poweron,
    .poweroff = reader_epd_poweroff,
    .measure_vcom = reader_epd_measure_vcom,
    .get_temperature = reader_epd_ambient_temperature,
    .set_vcom = reader_epd_set_vcom,
    .gpio_set_direction = reader_u2_gpio_set_dir,
    .gpio_read = reader_u2_gpio_read,
    .gpio_write = reader_u2_gpio_write,
};

/* ============================================================================
 * Reader V1 Peripheral API (U13 @ 0x21, U7 RTC @ 0x51, LED2, VBAT ADC, Sleep)
 * ============================================================================ */

static uint8_t bcd_to_dec(uint8_t bcd) {
    return (uint8_t)(((bcd >> 4) * 10u) + (bcd & 0x0Fu));
}

static uint8_t dec_to_bcd(uint8_t dec) {
    return (uint8_t)(((dec / 10u) << 4) | (dec % 10u));
}

i2c_master_bus_handle_t reader_v1_get_i2c_bus(void) {
    return epd_state.i2c.bus;
}

esp_err_t reader_v1_periph_init(i2c_master_bus_handle_t bus) {
#ifndef CONFIG_IDF_TARGET_ESP32S3
    (void)bus;
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (periph.initialized) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t target_bus = bus ? bus : epd_state.i2c.bus;
    if (target_bus == NULL) {
        ESP_LOGE(TAG, "No I2C bus available. Call epd_init() first or pass a valid bus handle.");
        return ESP_ERR_INVALID_STATE;
    }

    memset(&periph, 0, sizeof(periph));
    periph.bus = target_bus;

    // 1. Attach U13 (PCA9535PW #2 @ 0x21)
    i2c_device_config_t pca_ui_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = READER_V1_ADDR_PCA_UI,
        .scl_speed_hz = READER_V1_I2C_SPEED_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(periph.bus, &pca_ui_cfg, &periph.pca_ui);
    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to attach U13 PCA9535 @ 0x%02X: %s",
            READER_V1_ADDR_PCA_UI,
            esp_err_to_name(err)
        );
        goto fail;
    }

    // Configure U13 Port 0 (all 8 buttons = input, externally pulled up by R_PU1..8)
    err = pca9555_set_config(periph.pca_ui, U13_P0_CONFIG_ALL_INPUT, 0);
    if (err != ESP_OK) {
        goto fail;
    }

    // Configure U13 Port 1: SD_PWR_EN = 1 (SD OFF initially), EXT_IO & spares = OUT 0 (no float)
    periph.u13_p1_dir = U13_P1_BASE_INPUT_MASK;
    periph.u13_p1_out = U13_P1_SD_PWR_EN;
    err = pca9555_set_value(periph.pca_ui, periph.u13_p1_out, 1);
    if (err != ESP_OK) {
        goto fail;
    }
    err = pca9555_set_config(periph.pca_ui, periph.u13_p1_dir, 1);
    if (err != ESP_OK) {
        goto fail;
    }
    // Dummy reads clear any initial latched ~INT state
    (void)pca9555_read_input(periph.pca_ui, 0);
    (void)pca9555_read_input(periph.pca_ui, 1);

    // 2. Attach U7 (PCF8563T RTC @ 0x51)
    i2c_device_config_t rtc_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = READER_V1_ADDR_PCF8563,
        .scl_speed_hz = READER_V1_I2C_SPEED_HZ,
    };
    err = i2c_master_bus_add_device(periph.bus, &rtc_cfg, &periph.rtc);
    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to attach U7 PCF8563T @ 0x%02X: %s",
            READER_V1_ADDR_PCF8563,
            esp_err_to_name(err)
        );
        goto fail;
    }

    // 3. Configure Software Status LED2 (GPIO46, active-high, external 10k pulldown)
    gpio_config_t led_cfg = {
        .pin_bit_mask = 1ULL << READER_V1_PIN_LED_SW,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&led_cfg);
    if (err != ESP_OK) {
        goto fail;
    }
    gpio_set_level(READER_V1_PIN_LED_SW, 0);

    // 4. Configure BTN_PWR (GPIO21, RTC wakeup) and U13_nINT (GPIO47) interrupts
    periph.input_sem = xSemaphoreCreateBinary();
    if (periph.input_sem == NULL) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    // Both BTN_PWR (active-low) and U13_nINT (open-drain active-low on any input change)
    // trigger on falling edge; avoids spurious wakeups when reading U13 releases ~INT high.
    gpio_config_t irq_cfg = {
        .pin_bit_mask = (1ULL << READER_V1_PIN_BTN_PWR) | (1ULL << READER_V1_PIN_U13_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,  // External 10k pull-ups R_PWR & R_INT2 present
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    err = gpio_config(&irq_cfg);
    if (err != ESP_OK) {
        goto fail;
    }
    err = ensure_gpio_isr_service();
    if (err != ESP_OK) {
        goto fail;
    }
    err = gpio_isr_handler_add(
        READER_V1_PIN_BTN_PWR, input_interrupt_handler, (void*)(intptr_t)READER_V1_PIN_BTN_PWR
    );
    if (err != ESP_OK) {
        goto fail;
    }
    err = gpio_isr_handler_add(
        READER_V1_PIN_U13_INT, input_interrupt_handler, (void*)(intptr_t)READER_V1_PIN_U13_INT
    );
    if (err != ESP_OK) {
        goto fail;
    }

    // 5. Configure Battery Voltage ADC (GPIO1 = ADC1_CH0, 680k/150k -> 0..0.76V -> 0dB atten)
    adc_oneshot_unit_init_cfg_t adc_init_cfg = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    err = adc_oneshot_new_unit(&adc_init_cfg, &periph.adc_handle);
    if (err == ESP_OK) {
        adc_oneshot_chan_cfg_t chan_cfg = {
            .bitwidth = ADC_BITWIDTH_DEFAULT,
            .atten = ADC_ATTEN_DB_0,
        };
        err = adc_oneshot_config_channel(periph.adc_handle, ADC_CHANNEL_0, &chan_cfg);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "VBAT ADC channel config failed: %s", esp_err_to_name(err));
        } else {
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
            adc_cali_curve_fitting_config_t cali_cfg = {
                .unit_id = ADC_UNIT_1,
                .chan = ADC_CHANNEL_0,
                .atten = ADC_ATTEN_DB_0,
                .bitwidth = ADC_BITWIDTH_DEFAULT,
            };
            if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &periph.adc_cali) == ESP_OK) {
                periph.adc_cali_ok = true;
            }
#endif
        }
    } else {
        ESP_LOGW(
            TAG, "ADC1 unit init skipped (%s); battery reading disabled", esp_err_to_name(err)
        );
    }

    periph.initialized = true;
    ESP_LOGI(TAG, "Reader V1 peripherals initialized (U13@0x21, U7@0x51, VBAT ADC, LED2)");
    return ESP_OK;

fail:
    reader_v1_periph_deinit();
    return err;
#endif
}

void reader_v1_periph_deinit(void) {
#ifdef CONFIG_IDF_TARGET_ESP32S3
    gpio_isr_handler_remove(READER_V1_PIN_BTN_PWR);
    gpio_isr_handler_remove(READER_V1_PIN_U13_INT);

    if (periph.adc_cali_ok && periph.adc_cali != NULL) {
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
        adc_cali_delete_scheme_curve_fitting(periph.adc_cali);
#endif
    }
    if (periph.adc_handle != NULL) {
        adc_oneshot_del_unit(periph.adc_handle);
    }
    if (periph.rtc != NULL) {
        i2c_master_bus_rm_device(periph.rtc);
    }
    if (periph.pca_ui != NULL) {
        i2c_master_bus_rm_device(periph.pca_ui);
    }
    if (periph.input_sem != NULL) {
        vSemaphoreDelete(periph.input_sem);
    }
    memset(&periph, 0, sizeof(periph));
#endif
}

bool reader_v1_wait_input_event(uint32_t timeout_ms) {
    if (!periph.initialized || periph.input_sem == NULL) {
        vTaskDelay(pdMS_TO_TICKS(timeout_ms > 50 ? 50 : timeout_ms));
        return false;
    }
    TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(periph.input_sem, ticks) == pdTRUE;
}

uint16_t reader_v1_read_buttons(void) {
#ifndef CONFIG_IDF_TARGET_ESP32S3
    return 0;
#else
    if (!periph.initialized || periph.pca_ui == NULL) {
        return 0;
    }
    // Reading both ports also clears U13's open-drain ~INT line.
    uint8_t p0 = pca9555_read_input(periph.pca_ui, 0);
    uint8_t p1 = pca9555_read_input(periph.pca_ui, 1);

    uint16_t pressed = (uint16_t)(~p0 & 0xFFu);  // IO0_0..IO0_7 -> bits 0..7
    if ((p1 & U13_P1_BTN_AUX2) == 0) {
        pressed |= READER_BTN_AUX2;
    }
    if (gpio_get_level(READER_V1_PIN_BTN_PWR) == 0) {
        pressed |= READER_BTN_PWR;
    }
    return pressed;
#endif
}

esp_err_t reader_v1_sd_power(bool enable) {
#ifndef CONFIG_IDF_TARGET_ESP32S3
    (void)enable;
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (!periph.initialized || periph.pca_ui == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (enable) {
        // Active-low PMOS gate: drive IO1_4 = 0 to turn ON 3.3V_SD
        periph.u13_p1_out &= (uint8_t)(~U13_P1_SD_PWR_EN);
        esp_err_t err = pca9555_set_value(periph.pca_ui, periph.u13_p1_out, 1);
        if (err == ESP_OK) {
            // Allow 3.3V_SD (C_SD1=10uF) to stabilize before SDMMC init
            vTaskDelay(pdMS_TO_TICKS(15));
        }
        return err;
    } else {
        // Isolate SDMMC GPIOs BEFORE cutting 3.3V_SD so ESP32-S3 cannot back-power TF card
        static const gpio_num_t sd_pins[] = {
            READER_V1_PIN_SD_D0, READER_V1_PIN_SD_D1,  READER_V1_PIN_SD_D2,
            READER_V1_PIN_SD_D3, READER_V1_PIN_SD_CLK, READER_V1_PIN_SD_CMD,
        };
        for (size_t i = 0; i < sizeof(sd_pins) / sizeof(sd_pins[0]); i++) {
            gpio_reset_pin(sd_pins[i]);
            gpio_set_direction(sd_pins[i], GPIO_MODE_INPUT);
            gpio_set_pull_mode(sd_pins[i], GPIO_FLOATING);
        }

        // Drive IO1_4 = 1 to turn OFF Q2 (3.3V_SD)
        periph.u13_p1_out |= U13_P1_SD_PWR_EN;
        return pca9555_set_value(periph.pca_ui, periph.u13_p1_out, 1);
    }
#endif
}

bool reader_v1_sd_is_inserted(void) {
    if (!periph.initialized || periph.pca_ui == NULL) {
        return false;
    }
    uint8_t p1 = pca9555_read_input(periph.pca_ui, 1);
    return (p1 & U13_P1_SD_CD) == 0;
}

reader_v1_charge_state_t reader_v1_get_charge_state(void) {
    if (!periph.initialized || periph.pca_ui == NULL) {
        return READER_CHARGE_NONE;
    }
    uint8_t p1 = pca9555_read_input(periph.pca_ui, 1);
    if ((p1 & U13_P1_CHRG_DET) == 0) {
        return READER_CHARGE_CHARGING;
    }
    if ((p1 & U13_P1_STDBY_DET) == 0) {
        return READER_CHARGE_FULL;
    }
    return READER_CHARGE_NONE;
}

void reader_v1_led_set(bool on) {
#ifdef CONFIG_IDF_TARGET_ESP32S3
    gpio_set_level(READER_V1_PIN_LED_SW, on ? 1 : 0);
#else
    (void)on;
#endif
}

esp_err_t reader_v1_ext_io_set_dir(bool is_input) {
    if (!periph.initialized || periph.pca_ui == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (is_input) {
        periph.u13_p1_dir |= U13_P1_EXT_IO;
    } else {
        periph.u13_p1_dir &= (uint8_t)(~U13_P1_EXT_IO);
    }
    return pca9555_set_config(periph.pca_ui, periph.u13_p1_dir, 1);
}

esp_err_t reader_v1_ext_io_write(bool level) {
    if (!periph.initialized || periph.pca_ui == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (level) {
        periph.u13_p1_out |= U13_P1_EXT_IO;
    } else {
        periph.u13_p1_out &= (uint8_t)(~U13_P1_EXT_IO);
    }
    return pca9555_set_value(periph.pca_ui, periph.u13_p1_out, 1);
}

bool reader_v1_ext_io_read(void) {
    if (!periph.initialized || periph.pca_ui == NULL) {
        return false;
    }
    return (pca9555_read_input(periph.pca_ui, 1) & U13_P1_EXT_IO) != 0;
}

int reader_v1_read_battery_mv(void) {
#ifndef CONFIG_IDF_TARGET_ESP32S3
    return -1;
#else
    if (!periph.initialized || periph.adc_handle == NULL) {
        return -1;
    }
    const int samples = 8;
    int sum = 0;
    for (int i = 0; i < samples; i++) {
        int raw = 0;
        if (adc_oneshot_read(periph.adc_handle, ADC_CHANNEL_0, &raw) != ESP_OK) {
            return -1;
        }
        sum += raw;
    }
    int avg_raw = sum / samples;
    int adc_mv = 0;
    if (periph.adc_cali_ok) {
        if (adc_cali_raw_to_voltage(periph.adc_cali, avg_raw, &adc_mv) != ESP_OK) {
            return -1;
        }
    } else {
        // Fallback nominal full-scale ~950mV at 0dB attenuation on ESP32-S3
        adc_mv = (avg_raw * 950) / 4095;
    }
    return (adc_mv * (READER_V1_VBAT_R_TOP_KOHM + READER_V1_VBAT_R_BOT_KOHM))
           / READER_V1_VBAT_R_BOT_KOHM;
#endif
}

esp_err_t reader_v1_rtc_get_time(struct tm* out_time) {
    if (!periph.initialized || periph.rtc == NULL || out_time == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t reg = PCF8563_REG_SEC;
    uint8_t buf[7] = { 0 };
    esp_err_t err
        = i2c_master_transmit_receive(periph.rtc, &reg, 1, buf, sizeof(buf), I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }

    memset(out_time, 0, sizeof(*out_time));
    out_time->tm_sec = bcd_to_dec(buf[0] & 0x7Fu);
    out_time->tm_min = bcd_to_dec(buf[1] & 0x7Fu);
    out_time->tm_hour = bcd_to_dec(buf[2] & 0x3Fu);
    out_time->tm_mday = bcd_to_dec(buf[3] & 0x3Fu);
    out_time->tm_wday = bcd_to_dec(buf[4] & 0x07u);
    int mon = bcd_to_dec(buf[5] & 0x1Fu);
    out_time->tm_mon = (mon > 0) ? (mon - 1) : 0;
    out_time->tm_year = bcd_to_dec(buf[6]) + 100;  // years since 1900 (2000..2099)

    if ((buf[0] & 0x80u) != 0) {
        ESP_LOGW(TAG, "PCF8563T VL flag set (clock integrity lost, time needs setting)");
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t reader_v1_rtc_set_time(const struct tm* time_val) {
    if (!periph.initialized || periph.rtc == NULL || time_val == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    // Ensure PCF8563T oscillator is running (CTRL1 STOP=0)
    uint8_t ctrl1[2] = { PCF8563_REG_CTRL1, 0x00 };
    esp_err_t err = i2c_master_transmit(periph.rtc, ctrl1, sizeof(ctrl1), I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t buf[8];
    buf[0] = PCF8563_REG_SEC;
    buf[1] = dec_to_bcd((uint8_t)time_val->tm_sec) & 0x7Fu;  // Clear VL flag
    buf[2] = dec_to_bcd((uint8_t)time_val->tm_min) & 0x7Fu;
    buf[3] = dec_to_bcd((uint8_t)time_val->tm_hour) & 0x3Fu;
    buf[4] = dec_to_bcd((uint8_t)time_val->tm_mday) & 0x3Fu;
    buf[5] = dec_to_bcd((uint8_t)time_val->tm_wday) & 0x07u;
    buf[6] = dec_to_bcd((uint8_t)(time_val->tm_mon + 1)) & 0x1Fu;
    buf[7] = dec_to_bcd((uint8_t)((time_val->tm_year >= 100) ? (time_val->tm_year - 100) : 0));
    return i2c_master_transmit(periph.rtc, buf, sizeof(buf), I2C_TIMEOUT_MS);
}

void reader_v1_enter_deep_sleep(bool wake_on_rtc_alarm) {
#ifdef CONFIG_IDF_TARGET_ESP32S3
    ESP_LOGI(TAG, "Preparing Reader V1 for Deep Sleep (wake_on_rtc=%d)...", wake_on_rtc_alarm);

    // 1. Wait for PWR button release so we don't wake immediately
    while (gpio_get_level(READER_V1_PIN_BTN_PWR) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    // 2. Turn off software LED2 & cut MicroSD 3.3V_SD power rail
    reader_v1_led_set(false);
    if (periph.initialized) {
        reader_v1_sd_power(false);
        reader_v1_periph_deinit();
    }

    // 3. Power down EPD rails and release EPD/I2C resources if initialized
    if (epd_state.i2c.pca != NULL) {
        epd_poweroff();
        epd_deinit();
    }

    // 4. Arm RTC GPIO wakeup: always wake on BTN_PWR (GPIO21 low); optionally RTC_INT (GPIO2 low)
    if (wake_on_rtc_alarm) {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 2, 0)
        uint64_t mask = (1ULL << READER_V1_PIN_BTN_PWR) | (1ULL << READER_V1_PIN_RTC_INT);
        ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW));
#else
        ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(READER_V1_PIN_BTN_PWR, 0));
#endif
    } else {
        ESP_ERROR_CHECK(esp_sleep_enable_ext0_wakeup(READER_V1_PIN_BTN_PWR, 0));
    }

    esp_deep_sleep_start();
#else
    (void)wake_on_rtc_alarm;
#endif
}
