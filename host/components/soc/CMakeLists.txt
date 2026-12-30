# Replaces ESP-IDF's soc component: the ESP32 descriptions instead of the empty
# "linux" ones, compiled straight from the ESP-IDF tree.
set(soc "$ENV{IDF_PATH}/components/soc")
idf_component_register(
    SRCS "${soc}/esp32/uart_periph.c" "${soc}/esp32/i2s_periph.c" "${soc}/esp32/gpio_periph.c"
         "${soc}/esp32/dac_periph.c" "${soc}/esp32/rtc_io_periph.c" "${soc}/lldesc.c"
    INCLUDE_DIRS "compat" "${soc}/esp32/include" "${soc}/esp32" "${soc}/esp32/register" "${soc}/include"
                 "${soc}/linux/include")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_build_get_property(build_dir BUILD_DIR)
    idf_build_get_property(python PYTHON)
    idf_build_get_property(host_sdkconfig SDKCONFIG)
    get_filename_component(host "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
    set(firmware_sdkconfig "${host}/../sdkconfig")
    execute_process(COMMAND ${python} "${host}/tools/gen_config.py" "${firmware_sdkconfig}" "${host_sdkconfig}"
                            "${build_dir}/sim/firmware_sdkconfig.h"
                    COMMAND_ERROR_IS_FATAL ANY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${firmware_sdkconfig}" "${host}/tools/gen_config.py")
    target_include_directories(${COMPONENT_LIB} PUBLIC "${build_dir}/sim")
    include("${host}/tools/firmware.cmake")
    sim_esp32_target(${COMPONENT_LIB})
    # UART0 = 0x3ff40000 and so on.
    target_link_libraries(${COMPONENT_LIB} INTERFACE "${soc}/esp32/ld/esp32.peripherals.ld")
endif()
