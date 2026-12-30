# The original DAC driver from the ESP-IDF tree, compiled for the ESP32.
set(src "$ENV{IDF_PATH}/components/esp_driver_dac")
idf_component_register(SRCS "${src}/dac_common.c" "${src}/dac_oneshot.c" "${src}/dac_continuous.c"
                            "${src}/esp32/dac_dma.c"
                       INCLUDE_DIRS "${src}/include"
                       REQUIRES soc hal esp_common freertos
                       PRIV_REQUIRES esp32_support esp_driver_gpio esp_driver_i2s)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_target(${COMPONENT_LIB})
endif()
