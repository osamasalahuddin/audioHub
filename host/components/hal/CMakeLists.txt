# Replaces ESP-IDF's hal component: the ESP32 register access layer.
set(hal "$ENV{IDF_PATH}/components/hal")
set(esp32_srcs "${hal}/uart_hal.c" "${hal}/uart_hal_iram.c" "${hal}/i2s_hal.c" "${hal}/gpio_hal.c"
               "${hal}/rtc_io_hal.c" "${hal}/esp32/gpio_hal_workaround.c")
idf_component_register(
    SRCS ${esp32_srcs} "${hal}/hal_utils.c"
    INCLUDE_DIRS "${hal}/platform_port/include" "${hal}/esp32/include" "${hal}/include" "${hal}/linux/include"
    REQUIRES soc
    PRIV_REQUIRES freertos esp_rom esp_hw_support)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_sources(${esp32_srcs})
endif()
