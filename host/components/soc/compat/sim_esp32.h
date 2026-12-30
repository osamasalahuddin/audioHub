/* Force-included in every source file that is really ESP32 firmware code: the
 * app, the drivers and the hardware models. ESP-IDF configures this build for
 * its "linux" target; these files must believe they are on an ESP32, with the
 * options of the firmware's own sdkconfig. */
#pragma once
#include "sdkconfig.h"
#ifndef __ASSEMBLER__
#include "freertos/FreeRTOS.h"      /* the kernel port itself is the Linux one */
void sim_yield_from_isr(void);
#undef portYIELD_FROM_ISR
#define portYIELD_FROM_ISR(...)     sim_yield_from_isr()
#endif
#undef CONFIG_IDF_TARGET_LINUX
#undef CONFIG_IDF_TARGET
#define CONFIG_IDF_TARGET           "esp32"
#define CONFIG_IDF_TARGET_ESP32     1
#include "firmware_sdkconfig.h"     /* generated from ../sdkconfig by tools/gen_config.py */
