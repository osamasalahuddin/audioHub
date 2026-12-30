# The original I2S driver from the ESP-IDF tree, compiled for the ESP32.
set(src "$ENV{IDF_PATH}/components/esp_driver_i2s")
idf_component_register(SRCS "${src}/i2s_common.c" "${src}/i2s_std.c" "${src}/i2s_platform.c"
                       INCLUDE_DIRS "${src}/include"
                       REQUIRES soc hal esp_common freertos
                       PRIV_REQUIRES esp32_support esp_driver_gpio)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_target(${COMPONENT_LIB})
endif()
