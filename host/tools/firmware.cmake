# Marks sources as ESP32 firmware rather than Linux code; see sim_esp32.h.
set(SIM_COMPAT "${CMAKE_CURRENT_LIST_DIR}/../components/soc/compat")

# A whole target: the ESP-IDF drivers.
function(sim_esp32_target lib)
    target_compile_options(${lib} PRIVATE "SHELL:-include ${SIM_COMPAT}/sim_esp32.h")
endfunction()

# Some files of a component.
function(sim_esp32_sources)
    set_source_files_properties(${ARGN} PROPERTIES COMPILE_OPTIONS "-include;${SIM_COMPAT}/sim_esp32.h")
endfunction()

# An app component, by name.
function(sim_firmware_component name)
    idf_component_get_property(lib ${name} COMPONENT_LIB)
    sim_esp32_target(${lib})
    # uint32_t is unsigned long on the Xtensa compiler and unsigned int here, so
    # code that prints it with %lu is right on the chip and only looks wrong
    # here. Pointers to size_t and UBaseType_t differ in the same harmless way.
    target_compile_options(${lib} PRIVATE "SHELL:-include ${SIM_COMPAT}/sim_firmware.h"
                                          -Wno-format -Wno-incompatible-pointer-types)
endfunction()
