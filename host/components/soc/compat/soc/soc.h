/* Shadows soc/soc.h: the register access macros go to the simulated bus
 * directly. It is the same model code that a trapped access ends up in, only
 * without the 5 us page fault. The UART driver moves every FIFO byte this way. */
#pragma once
#include_next "soc/soc.h"
#ifndef __ASSEMBLER__
#include <stdint.h>
uint32_t sim_bus_read(uint32_t addr);
void sim_bus_write(uint32_t addr, uint32_t val);
#undef READ_PERI_REG
#undef WRITE_PERI_REG
#define READ_PERI_REG(addr)         sim_bus_read((uint32_t)(addr))
#define WRITE_PERI_REG(addr, val)   sim_bus_write((uint32_t)(addr), (uint32_t)(val))
#endif
