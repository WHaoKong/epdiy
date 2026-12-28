/**
 * @file reader_v1_board.h
 * @brief Hardware pin definitions and peripheral API for EPDiy-Reader V1.
 *
 * Matches doc/hardware_reader_v1/HARDWARE_DESIGN.md & schematic.html (Rev 1.1):
 *  - MCU: ESP32-S3-WROOM-1-N16R8 (16MB Flash + 8MB Octal PSRAM; GPIO35..37 reserved)
 *  - Display: 34-pin 8-bit EPD (ED060KC1 / ED060KD1, 1448x1072, 300 PPI)
 *  - USB: Native USB-C on GPIO19 (D-) / GPIO20 (D+), no CH340C
 *  - Storage: MicroSD SDMMC 4-bit (GPIO9..14) + Q2 AO3401A PMOS power switch (3.3V_SD)
 *  - I2C (400kHz, SDA=GPIO39, SCL=GPIO40):
 *      - U3  TPS651851RSLR  @ 0x68 (EPD HV PMIC + TH1 NTC)
 *      - U7  PCF8563T       @ 0x51 (RTC, ~INT=GPIO2)
 *      - U2  PCA9535PW #1   @ 0x20 (EPD/TPS ctrl, ~INT=GPIO38)
 *      - U13 PCA9535PW #2   @ 0x21 (Plan C buttons, SD_CD, SD_PWR_EN, CHRG/STDBY, EXT_IO,
 * ~INT=GPIO47)
 *  - Buttons: SW_PWR on RTC GPIO21 + SW1..SW9 on U13 (DNP-safe with 100k pull-ups)
 *  - LEDs: LED1 hardware dual-color charge LED + LED2 software LED on GPIO46 (active-high)
 *  - 2x6 Debug Header: UART0 (43/44), I2C (39/40), EXT_GPIO (GPIO3), EXT_IO (U13 IO1_5), BOOT (0),
 * EN
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_err.h>
#include <sdkconfig.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * I2C Bus & Device Addresses
 * ============================================================================ */
#define READER_V1_I2C_PORT I2C_NUM_0
#define READER_V1_I2C_SDA GPIO_NUM_39
#define READER_V1_I2C_SCL GPIO_NUM_40
#define READER_V1_I2C_SPEED_HZ 400000

#define READER_V1_ADDR_TPS65185 0x68
#define READER_V1_ADDR_PCF8563 0x51
#define READER_V1_ADDR_PCA_EPD 0x20  // U2  (A2:A0 = 000)
#define READER_V1_ADDR_PCA_UI 0x21   // U13 (A2:A0 = 001)

/* ============================================================================
 * ESP32-S3 Native GPIO Map (GPIO35/36/37 reserved for internal Octal PSRAM!)
 * ============================================================================ */
// 34-pin EPD 8-bit parallel interface (U10)
#define READER_V1_PIN_EPD_XCL GPIO_NUM_4
#define READER_V1_PIN_EPD_D0 GPIO_NUM_5
#define READER_V1_PIN_EPD_D1 GPIO_NUM_6
#define READER_V1_PIN_EPD_D2 GPIO_NUM_7
#define READER_V1_PIN_EPD_D3 GPIO_NUM_15
#define READER_V1_PIN_EPD_D4 GPIO_NUM_16
#define READER_V1_PIN_EPD_D5 GPIO_NUM_17
#define READER_V1_PIN_EPD_D6 GPIO_NUM_18
#define READER_V1_PIN_EPD_D7 GPIO_NUM_8
#define READER_V1_PIN_EPD_XSTL GPIO_NUM_41
#define READER_V1_PIN_EPD_LEH GPIO_NUM_42
#define READER_V1_PIN_EPD_STV GPIO_NUM_45
#define READER_V1_PIN_EPD_CKV GPIO_NUM_48

// MicroSD SDMMC 4-bit bus (GPIO9..14, contiguous pins 17..22 on WROOM-1)
#define READER_V1_PIN_SD_D0 GPIO_NUM_9
#define READER_V1_PIN_SD_D1 GPIO_NUM_10
#define READER_V1_PIN_SD_D2 GPIO_NUM_11
#define READER_V1_PIN_SD_D3 GPIO_NUM_12
#define READER_V1_PIN_SD_CLK GPIO_NUM_13
#define READER_V1_PIN_SD_CMD GPIO_NUM_14

// System, Interrupts, ADC, LED, Debug Header
#define READER_V1_PIN_VBAT_ADC GPIO_NUM_1   // ADC1_CH0, R21=680k / R22=150k
#define READER_V1_PIN_RTC_INT GPIO_NUM_2    // PCF8563 ~INT (RTC wakeup capable)
#define READER_V1_PIN_EXT_GPIO GPIO_NUM_3   // 2x6 header Pin 7 (RTC/ADC/PWM)
#define READER_V1_PIN_BTN_PWR GPIO_NUM_21   // SW_PWR (RTC wakeup capable, active-low)
#define READER_V1_PIN_U2_INT GPIO_NUM_38    // U2 (0x20) ~INT
#define READER_V1_PIN_UART0_TX GPIO_NUM_43  // 2x6 header Pin 3
#define READER_V1_PIN_UART0_RX GPIO_NUM_44  // 2x6 header Pin 4
#define READER_V1_PIN_LED_SW GPIO_NUM_46    // Software LED2 (active-high, 10k pulldown)
#define READER_V1_PIN_U13_INT GPIO_NUM_47   // U13 (0x21) ~INT (buttons, SD_CD, charge)
#define READER_V1_PIN_BOOT GPIO_NUM_0       // SW_BOOT + 2x6 header Pin 9

// Battery voltage divider (R21 = 680k, R22 = 150k -> V_BAT = V_ADC * 830 / 150)
#define READER_V1_VBAT_R_TOP_KOHM 680
#define READER_V1_VBAT_R_BOT_KOHM 150

/* ============================================================================
 * Button Bitmasks (Plan C: 1 native RTC wakeup + 9 expander inputs, DNP-safe)
 * ============================================================================ */
typedef enum {
    READER_BTN_NONE = 0,
    READER_BTN_UP = (1u << 0),     // U13 IO0_0 (required)
    READER_BTN_DOWN = (1u << 1),   // U13 IO0_1 (required)
    READER_BTN_LEFT = (1u << 2),   // U13 IO0_2 (optional DNP)
    READER_BTN_RIGHT = (1u << 3),  // U13 IO0_3 (optional DNP)
    READER_BTN_OK = (1u << 4),     // U13 IO0_4 (required)
    READER_BTN_BACK = (1u << 5),   // U13 IO0_5 (required)
    READER_BTN_MENU = (1u << 6),   // U13 IO0_6 (optional DNP)
    READER_BTN_AUX1 = (1u << 7),   // U13 IO0_7 (optional DNP)
    READER_BTN_AUX2 = (1u << 8),   // U13 IO1_0 (optional DNP)
    READER_BTN_PWR = (1u << 9),    // ESP32-S3 GPIO21 (required, RTC wakeup)
} reader_v1_btn_t;

typedef enum {
    READER_CHARGE_NONE = 0,      // Not charging / USB unplugged
    READER_CHARGE_CHARGING = 1,  // TP4056 ~CHRG active (LED1 red)
    READER_CHARGE_FULL = 2,      // TP4056 ~STDBY active (LED1 green)
} reader_v1_charge_state_t;

/**
 * Get the I2C master bus handle currently used by epd_board_reader_v1.
 * Returns NULL if epd_init() has not been called yet.
 */
i2c_master_bus_handle_t reader_v1_get_i2c_bus(void);

/**
 * Initialize Reader V1 peripherals (U13 PCA9535@0x21, U7 PCF8563T@0x51,
 * LED2 on GPIO46, BTN_PWR on GPIO21, U13 ~INT on GPIO47, VBAT ADC on GPIO1).
 *
 * @param bus Optional shared I2C master bus handle. Pass NULL to automatically
 *            attach to the bus created by epd_init(&epd_board_reader_v1, ...).
 */
esp_err_t reader_v1_periph_init(i2c_master_bus_handle_t bus);

/**
 * Deinitialize Reader V1 peripherals (releases ISRs, ADC, and U13/U7 handles).
 * Must be called BEFORE epd_deinit() if the board owns the I2C bus.
 */
void reader_v1_periph_deinit(void);

/**
 * Block until any button (PWR or U13) or SD_CD / charge interrupt occurs, or timeout.
 *
 * @param timeout_ms Timeout in milliseconds (use portMAX_DELAY / UINT32_MAX to wait forever).
 * @return true if an interrupt event arrived, false on timeout.
 */
bool reader_v1_wait_input_event(uint32_t timeout_ms);

/**
 * Read all Plan C buttons as an active-high bitmask (1 = currently pressed).
 * Unpopulated (DNP) buttons stay pulled high by R_PU1..R_PU9 and read as 0.
 */
uint16_t reader_v1_read_buttons(void);

/**
 * Control the MicroSD card PMOS power switch (Q2 AO3401A via U13 IO1_4).
 * When disabling, GPIO9..14 are also reset to High-Z (no pull-up) to prevent
 * back-powering the TF card through data lines before Deep Sleep.
 *
 * Note: Unmount FATFS and call sdmmc_host_deinit() BEFORE calling reader_v1_sd_power(false).
 */
esp_err_t reader_v1_sd_power(bool enable);

/**
 * Check whether a MicroSD card is inserted (U13 IO1_1, active-low).
 */
bool reader_v1_sd_is_inserted(void);

/**
 * Read TP4056 charging status via isolated Schottky inputs on U13 (IO1_2 / IO1_3).
 */
reader_v1_charge_state_t reader_v1_get_charge_state(void);

/**
 * Set the software status LED2 (GPIO46, active-high).
 */
void reader_v1_led_set(bool on);

/**
 * Control the 2x6 debug header Pin 8 extended I/O (U13 IO1_5).
 */
esp_err_t reader_v1_ext_io_set_dir(bool is_input);
esp_err_t reader_v1_ext_io_write(bool level);
bool reader_v1_ext_io_read(void);

/**
 * Read lithium battery voltage in millivolts via GPIO1 (ADC1_CH0, 680k/150k divider).
 * Returns -1 on error.
 */
int reader_v1_read_battery_mv(void);

/**
 * Read / set calendar time on U7 (PCF8563T RTC @ 0x51).
 * reader_v1_rtc_get_time() returns ESP_ERR_INVALID_STATE if the RTC VL
 * (voltage-low / clock integrity lost) flag is set (time needs setting).
 */
esp_err_t reader_v1_rtc_get_time(struct tm* out_time);
esp_err_t reader_v1_rtc_set_time(const struct tm* time_val);

/**
 * Execute the full ultra-low-power Deep Sleep sequence:
 *  1. Turn off LED2 (GPIO46 = 0)
 *  2. Cut 3.3V_SD via Q2 and float GPIO9..14 (caller must unmount SD first)
 *  3. Shut down EPD power rails (epd_poweroff)
 *  4. Deinit peripherals & EPD driver cleanly
 *  5. Arm RTC wakeup on GPIO21 (BTN_PWR) and optionally GPIO2 (RTC_INT)
 *  6. Enter esp_deep_sleep_start() (does not return)
 */
void reader_v1_enter_deep_sleep(bool wake_on_rtc_alarm);

#ifdef __cplusplus
}
#endif
