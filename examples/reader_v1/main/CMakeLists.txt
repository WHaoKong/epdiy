set(app_sources
    "main.c"
    "reader_config.c"
    "reader_power.c"
    "reader_input.c"
    "reader_storage.c"
    "reader_display.c"
    "reader_encoding.c"
    "reader_font.c"
    "reader_txt.c"
    "reader_zip.c"
    "reader_epub.c"
    "reader_image.c"
    "reader_cbz.c"
    "reader_cover.c"
    "reader_ota.c"
    "reader_wifi.c"
    "reader_usb_msc.c"
    "reader_ui.c"
)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "." "../../demo/main"
    REQUIRES epdiy esp_rom fatfs sdmmc driver nvs_flash app_update esp_wifi esp_netif esp_event esp_http_server lwip
)

if(CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 12)
    target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=bidi-chars=)
endif()
