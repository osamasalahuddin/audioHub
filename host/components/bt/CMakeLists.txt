# Bluetooth, faked at the esp_* API. The headers are ESP-IDF's own.
set(bt "$ENV{IDF_PATH}/components/bt")
idf_component_register(SRCS "bt_sim.c"
                       INCLUDE_DIRS "${bt}/include/esp32/include" "${bt}/host/bluedroid/api/include/api"
                       REQUIRES esp_common
                       PRIV_REQUIRES sim_hw json freertos log)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_target(${COMPONENT_LIB})
endif()
