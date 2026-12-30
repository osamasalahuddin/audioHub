#pragma once
#include "sdkconfig.h"
#include_next "soc/soc_caps.h"
#ifndef CONFIG_IDF_TARGET_ESP32
/* The host side of ESP-IDF: NVS would reach for the chip's AES unit. */
#undef SOC_AES_SUPPORTED
#endif
