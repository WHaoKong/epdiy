/**
 * @file reader_types.h
 * @brief Shared types, constants, and central event definitions for EPDiy-Reader V1.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <reader_v1_board.h>

#ifdef __cplusplus
extern "C" {
#endif

#define READER_SD_MOUNT "/sdcard"
#define READER_SYS_DIR "/sdcard/.reader"
#define READER_FONT_DIR "/sdcard/.reader/fonts"
#define READER_COVER_DIR "/sdcard/.reader/covers"
#define READER_IDX_DIR "/sdcard/.reader/idx"
#define READER_GBK_TABLE_PATH "/sdcard/.reader/gbk2uni.bin"

#define READER_PATH_MAX 192
#define READER_NAME_MAX 96
#define READER_PROGRESS_SLOTS 16
#define READER_MAX_BOOKS 128

typedef enum {
    RKEY_NONE = 0,
    RKEY_UP,
    RKEY_DOWN,
    RKEY_LEFT,
    RKEY_RIGHT,
    RKEY_OK,
    RKEY_BACK,
    RKEY_MENU,
    RKEY_AUX1,
    RKEY_AUX2,
    RKEY_PWR,
} reader_key_action_t;

typedef enum {
    RPRESS_SHORT = 0,
    RPRESS_LONG,
    RPRESS_REPEAT,
} reader_key_press_t;

typedef enum {
    REVT_NONE = 0,
    REVT_KEY,
    REVT_SD_CHANGED,
    REVT_CHARGE_CHANGED,
    REVT_IDLE_SD_OFF,
    REVT_AUTO_SLEEP,
    REVT_BATTERY_LOW,
} reader_event_type_t;

typedef struct {
    reader_event_type_t type;
    union {
        struct {
            reader_key_action_t action;
            reader_key_press_t press;
            uint16_t raw_mask;
        } key;
        bool sd_inserted;
        reader_v1_charge_state_t charge_state;
        int battery_mv;
    } data;
} reader_event_t;

typedef enum {
    RBOOK_DIR = 0,
    RBOOK_TXT,
    RBOOK_MD,
    RBOOK_EPUB,
    RBOOK_CBZ,
    RBOOK_IMG,
    RBOOK_PDF,
} reader_book_format_t;

typedef struct {
    char path[READER_PATH_MAX];
    char name[READER_NAME_MAX];
    uint32_t file_size;
    reader_book_format_t format;
    bool is_dir;
} reader_book_info_t;

static inline uint64_t reader_fnv1a64(const char* str) {
    uint64_t h = 14695981039346656037ULL;
    if (str == NULL) {
        return h;
    }
    while (*str != '\0') {
        h ^= (uint8_t)(*str++);
        h *= 1099511628211ULL;
    }
    return h;
}

#ifdef __cplusplus
}
#endif
