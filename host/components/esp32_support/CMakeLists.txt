# The parts of esp_hw_support and the boot ROM that the drivers call.
set(hw "$ENV{IDF_PATH}/components/esp_hw_support")
set(mm "$ENV{IDF_PATH}/components/esp_mm")
idf_component_register(SRCS "src/clock.c" "src/rom.c" "src/system.c" "src/flash.c"
                            "${hw}/periph_ctrl.c" "${hw}/esp_gpio_reserve.c" "${hw}/esp_clock_output.c"
                            "$ENV{IDF_PATH}/components/esp_rom/patches/esp_rom_gpio.c"
                       INCLUDE_DIRS "${mm}/include"
                       REQUIRES sim_hw soc hal esp_hw_support esp_rom esp_pm heap esp_system
                       PRIV_REQUIRES freertos esp_driver_gpio esp_partition)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_target(${COMPONENT_LIB})
    idf_build_get_property(build_dir BUILD_DIR)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BUILD_DIR="${build_dir}")
    target_include_directories(${COMPONENT_LIB} PUBLIC "$ENV{IDF_PATH}/components/esp_rom/esp32/include"
                                                       "$ENV{IDF_PATH}/components/esp_rom/esp32/include/esp32")
endif()
