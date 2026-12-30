/* pool.c - creates the shared memory pool and maps it over the ESP32's address space.
 *
 * The app is a 32 bit, non-PIE executable, so the chip's peripheral addresses
 * are ordinary free addresses in our process. The register file is mapped twice:
 *   - at its real address with no access rights, so that any load or store
 *     the drivers make traps into the model (trap.c)
 *   - readable and writable wherever the kernel likes, for the models. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#include "sim_hw.h"

sim_pool_t *g_pool;

static const struct { const char *name; uint32_t capacity; } s_rings[SIM_RING_COUNT] = {
    [SIM_RING_UART0_TX]    = {"uart0.tx", 1 << 18},
    [SIM_RING_UART1_TX]    = {"uart1.tx", 1 << 18},
    [SIM_RING_UART2_TX]    = {"uart2.tx", 1 << 18},
    [SIM_RING_UART0_RX]    = {"uart0.rx", 1 << 16},
    [SIM_RING_UART1_RX]    = {"uart1.rx", 1 << 16},
    [SIM_RING_UART2_RX]    = {"uart2.rx", 1 << 16},
    [SIM_RING_UART0_RXLOG] = {"uart0.rxlog", 1 << 16},
    [SIM_RING_UART1_RXLOG] = {"uart1.rxlog", 1 << 16},
    [SIM_RING_UART2_RXLOG] = {"uart2.rxlog", 1 << 16},
    [SIM_RING_UART0_RXNET] = {"uart0.rxnet", 1 << 16},
    [SIM_RING_UART1_RXNET] = {"uart1.rxnet", 1 << 16},
    [SIM_RING_UART2_RXNET] = {"uart2.rxnet", 1 << 16},
    [SIM_RING_I2S0_TX]     = {"i2s0.tx", 1 << 19},
    [SIM_RING_I2S1_TX]     = {"i2s1.tx", 1 << 19},
    [SIM_RING_I2S0_RX]     = {"i2s0.rx", 1 << 17},
    [SIM_RING_I2S1_RX]     = {"i2s1.rx", 1 << 17},
    [SIM_RING_I2S0_RXNET]  = {"i2s0.rxnet", 1 << 17},
    [SIM_RING_I2S1_RXNET]  = {"i2s1.rxnet", 1 << 17},
    [SIM_RING_DAC]         = {"dac", 1 << 18},
    [SIM_RING_BT_PCM]      = {"bt.pcm", 1 << 17},
    [SIM_RING_BT_PCMNET]   = {"bt.pcmnet", 1 << 17},
    [SIM_RING_CTL_CMD]     = {"ctl.cmd", 1 << 16},
    [SIM_RING_CTL_EVT]     = {"ctl.evt", 1 << 18},
};

static void die(const char *what)
{
    fprintf(stderr, "sim: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void map_fixed(uint32_t addr, size_t len, int prot, int fd, off_t off)
{
    void *want = (void *)(uintptr_t)addr;
    void *p = mmap(want, len, prot, MAP_FIXED_NOREPLACE | (fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED), fd, off);
    if (p != want) {
        if (p != MAP_FAILED) {
            errno = EEXIST;
        }
        fprintf(stderr, "sim: chip address 0x%08x is taken; is this a 32 bit, non-PIE build?\n", addr);
        die("mmap");
    }
}

void sim_pool_init(void)
{
    const char *name = getenv("SIM_NAME");
    char path[128];
    snprintf(path, sizeof(path), "/dev/shm/%s", name && *name ? name : "audiohub_sim");

    /* One simulator per name: the running one holds a lock on its pool. */
    int old = open(path, O_RDWR | O_CLOEXEC);
    if (old >= 0) {
        if (flock(old, LOCK_EX | LOCK_NB) != 0) {
            fprintf(stderr, "sim: another simulator is using %s. Stop it, or set SIM_NAME and SIM_PORT_BASE.\n", path);
            exit(1);
        }
        unlink(path);
        close(old);
    }
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        die(path);
    }
    flock(fd, LOCK_EX | LOCK_NB);   /* held until we exit */

    uint32_t size = SIM_RINGS_OFF;
    for (int i = 0; i < SIM_RING_COUNT; i++) {
        size += s_rings[i].capacity;
    }
    if (ftruncate(fd, size) != 0) {
        die("ftruncate");
    }
    g_pool = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (g_pool == MAP_FAILED) {
        die("mmap pool");
    }

    map_fixed(SIM_REGS_BASE, SIM_REGS_SIZE, PROT_NONE, fd, SIM_REGS_OFF);
    map_fixed(SIM_DRAM_BASE, SIM_DRAM_SIZE, PROT_READ | PROT_WRITE, fd, SIM_DRAM_OFF);
    map_fixed(0x60000000u, 0x30000, PROT_NONE, -1, 0);  /* the AHB alias, used for the UART TX FIFOs */

    g_pool->version = SIM_POOL_VERSION;
    g_pool->pool_size = size;
    g_pool->pid = (uint32_t)getpid();
    g_pool->ring_count = SIM_RING_COUNT;
    uint32_t off = SIM_RINGS_OFF;
    for (int i = 0; i < SIM_RING_COUNT; i++) {
        sim_ring_t *r = &g_pool->ring[i];
        strncpy(r->name, s_rings[i].name, sizeof(r->name) - 1);
        r->capacity = s_rings[i].capacity;
        r->data_off = off;
        off += r->capacity;
    }
}

static inline uint8_t *ring_data(const sim_ring_t *r)
{
    return (uint8_t *)g_pool + r->data_off;
}

static void copy_in(sim_ring_t *r, uint32_t pos, const uint8_t *src, uint32_t len)
{
    uint32_t at = pos & (r->capacity - 1);
    uint32_t first = len < r->capacity - at ? len : r->capacity - at;
    memcpy(ring_data(r) + at, src, first);
    memcpy(ring_data(r), src + first, len - first);
}

static void copy_out(const sim_ring_t *r, uint32_t pos, uint8_t *dst, uint32_t len)
{
    uint32_t at = pos & (r->capacity - 1);
    uint32_t first = len < r->capacity - at ? len : r->capacity - at;
    memcpy(dst, ring_data(r) + at, first);
    memcpy(dst + first, ring_data(r), len - first);
}

uint32_t sim_ring_used(const sim_ring_t *r)
{
    uint32_t used = __atomic_load_n(&r->wr, __ATOMIC_ACQUIRE) - __atomic_load_n(&r->rd, __ATOMIC_ACQUIRE);
    return used <= r->capacity ? used : r->capacity;
}

uint32_t sim_ring_space(const sim_ring_t *r)
{
    return r->capacity - sim_ring_used(r);
}

void sim_ring_put(sim_ring_t *r, const void *data, uint32_t len)
{
    const uint8_t *p = data;
    if (len > r->capacity) {
        p += len - r->capacity;
        len = r->capacity;
    }
    uint32_t wr = r->wr;
    copy_in(r, wr, p, len);
    __atomic_store_n(&r->wr, wr + len, __ATOMIC_RELEASE);
}

uint32_t sim_ring_push(sim_ring_t *r, const void *data, uint32_t len)
{
    uint32_t space = sim_ring_space(r);
    if (len > space) {
        len = space;
    }
    uint32_t wr = r->wr;
    copy_in(r, wr, data, len);
    __atomic_store_n(&r->wr, wr + len, __ATOMIC_RELEASE);
    return len;
}

uint32_t sim_ring_pull(sim_ring_t *r, void *data, uint32_t len)
{
    uint32_t wr = __atomic_load_n(&r->wr, __ATOMIC_ACQUIRE);
    uint32_t rd = r->rd;
    if (wr - rd > r->capacity) {    /* the producer overran it: resynchronise */
        rd = wr - r->capacity;
    }
    if (len > wr - rd) {
        len = wr - rd;
    }
    copy_out(r, rd, data, len);
    __atomic_store_n(&r->rd, rd + len, __ATOMIC_RELEASE);
    return len;
}

uint32_t sim_ring_peek(const sim_ring_t *r, uint32_t *pos, void *data, uint32_t len, uint32_t *lost)
{
    uint32_t wr = __atomic_load_n(&r->wr, __ATOMIC_ACQUIRE);
    if (wr - *pos > r->capacity) {
        uint32_t to = wr - r->capacity / 2;
        if (lost) {
            *lost += to - *pos;
        }
        *pos = to;
    }
    if (len > wr - *pos) {
        len = wr - *pos;
    }
    copy_out(r, *pos, data, len);
    *pos += len;
    return len;
}
