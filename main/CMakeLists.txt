idf_component_register(
    SRCS "logstore.c" "logbuf.c" "main.c" "voice_sm.c" "selftest.c" "sen0539.c" "ir.c" "tv_actions.c" "bed.c" "audio.c" "button.c" "fault.c" "logbuf.c" "logstore.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_i2c esp_driver_rmt esp_driver_uart esp_driver_ledc esp_driver_gpio
             nvs_flash esp_timer spiffs
)
