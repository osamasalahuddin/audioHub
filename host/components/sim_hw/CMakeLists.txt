idf_component_register(SRCS "src/pool.c" "src/trap.c" "src/intr.c" "src/engine.c" "src/uart.c" "src/i2s.c"
                            "src/misc.c" "src/server.c" "src/control.c" "src/glue.c" "src/worker.c"
                       INCLUDE_DIRS "include"
                       REQUIRES soc
                       PRIV_REQUIRES freertos json esp_hw_support esp_rom esp32_support hal heap)

# The struct layouts and the register addresses are the ESP32's.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-parameter)

# Chip addresses only fit a 32 bit executable at a fixed address.
target_link_options(${COMPONENT_LIB} INTERFACE -no-pie)

# FreeRTOS tasks are threads that can be suspended at any instruction, also while
# holding a lock inside glibc. Wrapping these keeps the tick out of malloc and
# stdio; see glue.c. The signal functions are wrapped for the trap; see trap.c.
foreach(f pthread_sigmask sigaction signal malloc calloc realloc free vprintf printf puts putchar
          heap_caps_malloc heap_caps_calloc heap_caps_realloc heap_caps_free
          heap_caps_aligned_alloc heap_caps_aligned_calloc heap_caps_aligned_free)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=${f}")
endforeach()

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/firmware.cmake")
    sim_esp32_sources("src/uart.c" "src/i2s.c" "src/misc.c")
endif()
