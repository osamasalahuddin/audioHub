# The original GPIO driver from the ESP-IDF tree, compiled for the ESP32.
set(src "$ENV{IDF_PATH}/components/esp_driver_gpio")
idf_component_register(SRCS "${src}/src/gpio.c" "${src}/src/rtc_io.c"
                       INCLUDE_DIRS "${src}/include"
                       REQUIRES soc hal esp_common
                       PRIV_REQUIRES esp32_support)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_target(${COMPONENT_LIB})
endif()
