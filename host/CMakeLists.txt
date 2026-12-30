# The audioHub firmware as a 32 bit Linux program. Build it with bin/hidf, which
# passes the compiler flags this needs. The sources are the ones in ../main.
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/components" "${CMAKE_CURRENT_LIST_DIR}/../main")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(audioHub_host)

include(${CMAKE_CURRENT_LIST_DIR}/tools/firmware.cmake)
sim_firmware_component(main)
