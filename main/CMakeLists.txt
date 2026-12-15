idf_component_register(
    SRCS "main.c" "voice_sm.c" "selftest.c" "sen0539.c" "ir.c" "tv_actions.c" "bed.c" "audio.c" "button.c"
         "fault.c" "logbuf.c" "logstore.c" "web.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_i2c esp_driver_rmt esp_driver_uart esp_driver_ledc esp_driver_gpio
             nvs_flash esp_timer spiffs esp_wifi esp_netif esp_event esp_http_server
)
