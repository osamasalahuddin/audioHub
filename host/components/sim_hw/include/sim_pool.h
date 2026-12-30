/* sim_pool.h - layout of the shared memory pool, /dev/shm/<SIM_NAME>.
 *
 * This header has no ESP-IDF dependencies: include it from any external C or
 * C++ program (32 or 64 bit) to look at, or drive, the simulated chip.
 * host/bin/simlib.py is the Python equivalent.
 *
 * Everything is little endian. All offsets are from the start of the pool.
 */
#pragma once
#include <stdint.h>

#define SIM_POOL_MAGIC      0x42554841u /* "AHUB" */
#define SIM_POOL_VERSION    1u

/* Live register file: the byte at pool offset SIM_REGS_OFF + (addr - SIM_REGS_BASE)
 * is the register at chip address `addr`. Reading it here has no side effects
 * (reading a FIFO register does not pop it). Treat it as read only. */
#define SIM_REGS_BASE       0x3ff00000u
#define SIM_REGS_SIZE       0x00080000u
#define SIM_REGS_OFF        0x00004000u

/* The DMA capable part of the chip's DRAM, at its real address. */
#define SIM_DRAM_BASE       0x3ffae000u
#define SIM_DRAM_SIZE       0x00052000u
#define SIM_DRAM_OFF        (SIM_REGS_OFF + SIM_REGS_SIZE)

#define SIM_RINGS_OFF       (SIM_DRAM_OFF + SIM_DRAM_SIZE)

/* Byte rings. wr and rd are free running; the byte at position p is at
 * data_off + (p % capacity), capacity is a power of two.
 *
 * "out" rings are produced by the simulated chip and never block it: keep your
 * own read position, and if wr - pos > capacity you were too slow.
 * "in" rings are produced by you: write data, then advance wr. Never let
 * wr - rd exceed capacity. The chip advances rd. */
typedef struct {
    char name[24];
    uint32_t capacity;
    uint32_t data_off;
    volatile uint32_t wr;
    volatile uint32_t rd;
    uint32_t reserved[6];
} sim_ring_t; /* 64 bytes */

enum {
    SIM_RING_UART0_TX, SIM_RING_UART1_TX, SIM_RING_UART2_TX,       /* out: bytes leaving the TX pin */
    SIM_RING_UART0_RX, SIM_RING_UART1_RX, SIM_RING_UART2_RX,       /* in:  bytes for the RX pin */
    SIM_RING_UART0_RXLOG, SIM_RING_UART1_RXLOG, SIM_RING_UART2_RXLOG, /* out: bytes that arrived on the RX pin */
    SIM_RING_UART0_RXNET, SIM_RING_UART1_RXNET, SIM_RING_UART2_RXNET, /* internal: from the TCP ports */
    SIM_RING_I2S0_TX, SIM_RING_I2S1_TX,                            /* out: PCM on the data-out pin */
    SIM_RING_I2S0_RX, SIM_RING_I2S1_RX,                            /* in:  PCM for the data-in pin */
    SIM_RING_I2S0_RXNET, SIM_RING_I2S1_RXNET,                      /* internal: from the TCP ports */
    SIM_RING_DAC,                                                  /* out: u8 pairs: DAC1 (GPIO25), DAC2 (GPIO26) */
    SIM_RING_BT_PCM,                                               /* in:  s16le PCM the "phone" is playing */
    SIM_RING_BT_PCMNET,                                            /* internal: from the TCP port */
    SIM_RING_CTL_CMD,                                              /* in:  JSON command lines */
    SIM_RING_CTL_EVT,                                              /* out: JSON replies and events */
    SIM_RING_COUNT
};

typedef struct {
    uint32_t enabled;       /* bus clock on and out of reset */
    uint32_t baud;
    uint32_t data_bits;
    uint32_t parity;        /* 0 none, 2 even, 3 odd */
    uint32_t stop_bits_x2;  /* 2, 3 or 4 */
    int32_t  tx_pin;        /* -1 when not routed to a pin */
    int32_t  rx_pin;
    uint32_t tx_fifo;       /* fill levels */
    uint32_t rx_fifo;
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    uint32_t rx_overflows;  /* bytes lost because the RX FIFO was full */
    uint32_t tx_unrouted;   /* bytes sent while TX was not routed to a pin */
    uint32_t cts;           /* level driven by the outside, 1 = clear to send */
    uint32_t reserved[2];
} sim_uart_status_t; /* 64 bytes */

typedef struct {
    uint32_t tx_running;
    uint32_t tx_rate;       /* frames per second */
    uint32_t tx_bits;
    uint32_t tx_channels;
    int32_t  dout_pin;
    int32_t  bck_pin;
    int32_t  ws_pin;
    uint32_t tx_bytes;
    uint32_t tx_dma_errors;
    uint32_t dac_mode;      /* output goes to the internal DAC */
    uint32_t rx_running;
    uint32_t rx_rate;
    uint32_t rx_bits;
    uint32_t rx_channels;
    int32_t  din_pin;
    uint32_t rx_bytes;
} sim_i2s_status_t; /* 64 bytes */

typedef struct {
    uint32_t enabled;       /* bit 0: DAC1 (GPIO25), bit 1: DAC2 (GPIO26) */
    uint32_t rate;          /* conversions per second and channel, 0 = static level */
    uint32_t level[2];      /* last output, 0..255 */
    uint32_t samples;
    uint32_t reserved[3];
} sim_dac_status_t; /* 32 bytes */

typedef struct {
    uint32_t stack_up;      /* A2DP sink initialised */
    uint32_t connectable;
    uint32_t discoverable;
    uint32_t connected;
    uint32_t streaming;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t packets;       /* delivered to the app */
    uint32_t packets_lost;  /* dropped by the simulated radio */
    uint32_t pcm_bytes;
    uint32_t underruns;     /* packets that were due with no PCM queued */
    uint32_t reserved;
    char     device_name[32];
} sim_bt_status_t; /* 80 bytes */

typedef struct {
    uint32_t ap_started;
    uint32_t channel;
    uint32_t stations;
    uint32_t udp_tx;        /* datagrams delivered to a station */
    uint32_t udp_dropped;   /* datagrams with nobody to receive them */
    uint32_t tcp_tx_bytes;
    uint32_t reserved[2];
    char     ssid[33];
    char     pad[15];
} sim_wifi_status_t; /* 80 bytes */

typedef struct {
    uint32_t magic;         /* written last, when the pool is ready */
    uint32_t version;
    uint32_t pool_size;
    uint32_t pid;
    uint32_t port_base;
    uint32_t engine_ticks;  /* counts up while the hardware thread runs */
    uint32_t reg_traps;     /* register accesses that went through the trap */
    uint32_t reg_fast;      /* register accesses through the macro path */
    uint32_t irqs;          /* ISR invocations */
    uint32_t ring_count;
    uint32_t reserved[6];
    sim_uart_status_t uart[3];
    sim_i2s_status_t i2s[2];
    sim_dac_status_t dac;
    sim_bt_status_t bt;
    sim_wifi_status_t wifi;
    uint8_t  pad[512];
    sim_ring_t ring[SIM_RING_COUNT];
} sim_pool_t;

#ifdef __cplusplus
static_assert(sizeof(sim_pool_t) <= SIM_REGS_OFF, "sim_pool_t too big");
#else
_Static_assert(sizeof(sim_ring_t) == 64, "sim_ring_t layout");
_Static_assert(sizeof(sim_pool_t) <= SIM_REGS_OFF, "sim_pool_t too big");
#endif
