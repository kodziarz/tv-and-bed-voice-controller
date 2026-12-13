idf_component_register(
    SRCS "main.c" "voice_sm.c" "selftest.c" "sen0539.c" "ir.c" "tv_actions.c" "bed.c" "audio.c" "button.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_i2c esp_driver_rmt esp_driver_i2s esp_driver_ledc esp_driver_gpio
             esp_driver_sdspi esp_driver_spi sdmmc fatfs nvs_flash esp_timer
)
