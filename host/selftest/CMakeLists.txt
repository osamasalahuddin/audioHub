# Exercises the simulated peripherals that the firmware's app_main() does not
# start at the moment. Run it with "hidf test".
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(selftest)
include(${CMAKE_CURRENT_LIST_DIR}/../tools/firmware.cmake)
sim_firmware_component(main)
