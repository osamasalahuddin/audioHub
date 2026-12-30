# The WiFi driver, faked at the esp_wifi API, and the network behind it.
set(wifi "$ENV{IDF_PATH}/components/esp_wifi")
idf_component_register(SRCS "wifi_sim.c" "net_sim.c"
                       INCLUDE_DIRS "${wifi}/include" "${wifi}/include/local"
                       REQUIRES esp_event esp_netif esp_timer lwip esp_hw_support
                       PRIV_REQUIRES sim_hw json freertos log)
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_target(${COMPONENT_LIB})
endif()
foreach(f connect send sendto recv recvfrom select bind accept close)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${f}")
endforeach()
