set(app "${CMAKE_CURRENT_LIST_DIR}/../../../main")
idf_component_register(SRCS "selftest.c" "${app}/softap_example_main.c" "${app}/udp_audio.c" "${app}/tcp_audio.c"
                       INCLUDE_DIRS "${app}"
                       PRIV_REQUIRES esp_wifi esp_driver_i2s esp_driver_dac esp_driver_uart esp_driver_gpio nvs_flash)
