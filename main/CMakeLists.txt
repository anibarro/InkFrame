idf_component_register(
    SRCS "app.c" "battery.c" "board.c" "clock.c" "draw.c" "image.c" "input.c" "photo.c" "screen.c" "settings.c" "storage.c"
         "touch.c" "ui.c" "video_format.c" "video_player.c"
         "pb.c" "qs_proto.c" "qs_mdns.c" "qs_weave.c" "qs_ble.c" "receive.c" "receive_screen.c"
         "rtc_wake_stub_buttons.c"
    INCLUDE_DIRS "."
    REQUIRES epd_fast ssd1681_fast game_audio ws154_pins ws154_power tjpgd
             fatfs sdmmc esp_driver_sdmmc esp_driver_gpio esp_driver_i2c esp_adc esp_timer esp_hw_support nvs_flash heap
             esp_wifi esp_netif esp_event lwip mbedtls bt)
