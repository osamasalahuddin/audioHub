/* Force-included in the app, after sim_esp32.h. On the chip, newlib, lwIP and
 * the kernel port bring these along with the headers the app does include. */
#pragma once
#ifndef __ASSEMBLER__
#include <errno.h>
#include <unistd.h>
#include "esp_system.h"
#endif
