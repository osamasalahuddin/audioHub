/* trap.c - the bus between unmodified driver code and the peripheral models.
 *
 * The register pages have no access rights, so a driver's `hw->int_clr.val = x`
 * raises SIGSEGV in the task that executed it. That task is now paused inside
 * the handler; we work out what it was trying to do, let the model perform the
 * access with all its side effects, and resume the task after the instruction.
 *
 * Plain MOVs (nearly everything a compiler emits for volatile accesses) are
 * decoded here. Anything else, such as `or dword [reg], 1`, is executed by the
 * real CPU on the backing page in single step mode, and the result is then
 * handed to the model. */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include "sim_hw.h"

#define AHB_BASE 0x60000000u
#define AHB_SIZE 0x00030000u
#define EFLAGS_TF 0x100

int __real_pthread_sigmask(int how, const sigset_t *set, sigset_t *old);
int __real_sigaction(int sig, const struct sigaction *act, struct sigaction *old);

/* ---- signal masking ---- */

/* The FreeRTOS port blocks every signal in critical sections. A page fault with
 * SIGSEGV blocked kills the process, so the two signals the trap needs always
 * stay open. t_isr: see intr.c. */
__thread int t_sim_isr;

int __wrap_pthread_sigmask(int how, const sigset_t *set, sigset_t *old)
{
    if (set && how == SIG_UNBLOCK && t_sim_isr) {
        /* The end of a critical section inside an ISR. Interrupts stay off until it returns. */
        return old ? __real_pthread_sigmask(SIG_BLOCK, NULL, old) : 0;
    }
    sigset_t s;
    if (set && how != SIG_UNBLOCK) {
        s = *set;
        sigdelset(&s, SIGSEGV);
        sigdelset(&s, SIGTRAP);
        set = &s;
    }
    return __real_pthread_sigmask(how, set, old);
}

int __wrap_sigaction(int sig, const struct sigaction *act, struct sigaction *old)
{
    struct sigaction a;
    if (act) {
        a = *act;
        sigdelset(&a.sa_mask, SIGSEGV);
        sigdelset(&a.sa_mask, SIGTRAP);
        act = &a;
    }
    return __real_sigaction(sig, act, old);
}

static void fill_mask(sigset_t *s)
{
    sigfillset(s);
    sigdelset(s, SIGSEGV);
    sigdelset(s, SIGTRAP);
    sigdelset(s, SIGINT);
}

_Static_assert(sizeof(sigset_t) <= sizeof(((sim_sig_t *)0)->mask), "sim_sig_t too small");

void sim_sig_block(sim_sig_t *s)
{
    s->skip = t_sim_isr != 0;
    if (!s->skip) {
        sigset_t all;
        fill_mask(&all);
        __real_pthread_sigmask(SIG_BLOCK, &all, (sigset_t *)s->mask);
    }
}

void sim_sig_restore(const sim_sig_t *s)
{
    if (!s->skip) {
        __real_pthread_sigmask(SIG_SETMASK, (const sigset_t *)s->mask, NULL);
    }
}

/* Held for well under a microsecond by either side, so spin a little before
 * sleeping: a wake-up by Linux costs more than the whole register access. */
static pthread_mutex_t s_hw = PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP;

void sim_hw_lock(void)
{
    pthread_mutex_lock(&s_hw);
}

void sim_hw_unlock(void)
{
    pthread_mutex_unlock(&s_hw);
}

/* ---- the bus ---- */

static uint32_t bus_read_locked(uint32_t addr)
{
    uint32_t v;
    addr &= ~3u;
    if (addr - AHB_BASE < AHB_SIZE) {
        addr = addr - AHB_BASE + 0x3ff40000u;
    }
    if (sim_uart_read(addr, &v)) {
        return v;
    }
    return SIM_REG(addr);
}

static void bus_write_locked(uint32_t addr, uint32_t val)
{
    addr &= ~3u;
    if (addr - AHB_BASE < AHB_SIZE) {
        addr = addr - AHB_BASE + 0x3ff40000u;
    }
    if (sim_uart_write(addr, val) || sim_i2s_write(addr, val) || sim_misc_write(addr, val)) {
        return;
    }
    SIM_REG(addr) = val;
}

static bool on_bus(uint32_t addr)
{
    return addr - SIM_REGS_BASE < SIM_REGS_SIZE || addr - AHB_BASE < AHB_SIZE;
}

uint32_t sim_bus_read(uint32_t addr)
{
    if (!on_bus(addr)) {
        return *(volatile uint32_t *)(uintptr_t)addr;
    }
    sim_sig_t s;
    sim_sig_block(&s);
    sim_hw_lock();
    uint32_t v = bus_read_locked(addr);
    g_pool->reg_fast++;
    sim_hw_unlock();
    sim_sig_restore(&s);
    return v;
}

void sim_bus_write(uint32_t addr, uint32_t val)
{
    if (!on_bus(addr)) {
        *(volatile uint32_t *)(uintptr_t)addr = val;
        return;
    }
    sim_sig_t s;
    sim_sig_block(&s);
    sim_hw_lock();
    bus_write_locked(addr, val);
    g_pool->reg_fast++;
    sim_hw_unlock();
    sim_sig_restore(&s);
}

/* ---- instruction decoder ---- */

typedef struct {
    int len;            /* instruction length */
    int size;           /* access size in bytes */
    int reg;            /* register operand, or -1 for an immediate */
    uint32_t imm;
    int extend;         /* 0: keep the upper bits, 1: zero extend, 2: sign extend */
    int dst_size;       /* register size written when extending */
} insn_t;

static int modrm_len(const uint8_t *p)
{
    int mod = p[0] >> 6, rm = p[0] & 7, len = 1;
    if (mod == 3) {
        return 0;       /* register operand: not a memory access */
    }
    if (rm == 4) {
        len++;
        if (mod == 0 && (p[1] & 7) == 5) {
            len += 4;
        }
    } else if (mod == 0 && rm == 5) {
        len += 4;
    }
    return len + (mod == 1 ? 1 : mod == 2 ? 4 : 0);
}

static bool decode(const uint8_t *ip, insn_t *d)
{
    const uint8_t *p = ip;
    int opsize = 4;
    if (*p == 0x66) {
        opsize = 2;
        p++;
    }
    memset(d, 0, sizeof(*d));
    d->dst_size = opsize;
    uint8_t op = *p++;
    int m;
    switch (op) {
    case 0x88: case 0x89: case 0x8a: case 0x8b:
        if (!(m = modrm_len(p))) {
            return false;
        }
        d->size = op & 1 ? opsize : 1;
        d->reg = (p[0] >> 3) & 7;
        p += m;
        break;
    case 0xa0: case 0xa1: case 0xa2: case 0xa3:
        d->size = op & 1 ? opsize : 1;
        d->reg = 0;
        p += 4;
        break;
    case 0xc6: case 0xc7:
        if (((p[0] >> 3) & 7) || !(m = modrm_len(p))) {
            return false;
        }
        p += m;
        d->reg = -1;
        d->size = op & 1 ? opsize : 1;
        memcpy(&d->imm, p, d->size);
        p += d->size;
        break;
    case 0x0f:
        op = *p++;
        if ((op != 0xb6 && op != 0xb7 && op != 0xbe && op != 0xbf) || !(m = modrm_len(p))) {
            return false;
        }
        d->size = op & 1 ? 2 : 1;
        d->extend = op & 8 ? 2 : 1;
        d->reg = (p[0] >> 3) & 7;
        p += m;
        break;
    default:
        return false;
    }
    d->len = p - ip;
    return true;
}

static greg_t *greg(ucontext_t *uc, int reg)
{
    static const uint8_t map[8] = {REG_EAX, REG_ECX, REG_EDX, REG_EBX, REG_ESP, REG_EBP, REG_ESI, REG_EDI};
    return &uc->uc_mcontext.gregs[map[reg]];
}

static uint32_t reg_get(ucontext_t *uc, int reg, int size)
{
    if (size == 1 && reg >= 4) {
        return ((uint32_t)*greg(uc, reg - 4) >> 8) & 0xff;      /* AH, CH, DH, BH */
    }
    uint32_t v = *greg(uc, reg);
    return size == 4 ? v : v & ((1u << (size * 8)) - 1);
}

static void reg_set(ucontext_t *uc, int reg, int size, uint32_t v)
{
    if (size == 4) {
        *greg(uc, reg) = v;
    } else if (size == 2) {
        *greg(uc, reg) = ((uint32_t)*greg(uc, reg) & 0xffff0000u) | (v & 0xffff);
    } else if (reg >= 4) {
        *greg(uc, reg - 4) = ((uint32_t)*greg(uc, reg - 4) & 0xffff00ffu) | ((v & 0xff) << 8);
    } else {
        *greg(uc, reg) = ((uint32_t)*greg(uc, reg) & 0xffffff00u) | (v & 0xff);
    }
}

/* ---- fault handlers ---- */

typedef void (*handler_t)(int);
static handler_t s_app_segv;
handler_t __real_signal(int sig, handler_t fn);

/* The FreeRTOS port installs a SIGSEGV handler that prints a backtrace. Ours
 * must come first; it passes real crashes on. */
handler_t __wrap_signal(int sig, handler_t fn)
{
    if (sig == SIGSEGV) {
        handler_t old = s_app_segv;
        s_app_segv = fn;
        return old;
    }
    return __real_signal(sig, fn);
}

static __thread struct {
    bool active, write;
    uint32_t addr, before;
    sigset_t mask;
} t_step;

static void on_segv(int sig, siginfo_t *si, void *ctx)
{
    int saved_errno = errno;
    ucontext_t *uc = ctx;
    uint32_t addr = (uint32_t)(uintptr_t)si->si_addr;
    if (si->si_code <= 0 || !on_bus(addr)) {
        /* A genuine crash. Return with the default action so the core dump and
         * debugger show the faulting instruction. */
        static const char msg[] = "sim: segmentation fault in the application\n";
        (void)!write(2, msg, sizeof(msg) - 1);
        struct sigaction dfl = {.sa_handler = SIG_DFL};
        __real_sigaction(SIGSEGV, &dfl, NULL);
        if (s_app_segv && s_app_segv != SIG_DFL && s_app_segv != SIG_IGN) {
            s_app_segv(sig);
        }
        errno = saved_errno;
        return;
    }

    bool is_write = uc->uc_mcontext.gregs[REG_ERR] & 2;
    const uint8_t *ip = (const uint8_t *)(uintptr_t)uc->uc_mcontext.gregs[REG_EIP];
    int shift = (addr & 3) * 8;
    insn_t d;

    sim_hw_lock();
    g_pool->reg_traps++;
    if (decode(ip, &d) && (addr & 3) + d.size <= 4) {
        uint32_t mask = d.size == 4 ? ~0u : ((1u << (d.size * 8)) - 1) << shift;
        if (is_write) {
            uint32_t v = (d.reg < 0 ? d.imm : reg_get(uc, d.reg, d.size)) << shift;
            if (mask != ~0u && addr - SIM_REGS_BASE < SIM_REGS_SIZE) {
                v = (v & mask) | (SIM_REG(addr & ~3u) & ~mask);
            }
            bus_write_locked(addr, v);
        } else {
            uint32_t v = (bus_read_locked(addr) & mask) >> shift;
            if (d.extend) {
                if (d.extend == 2) {
                    v = d.size == 1 ? (uint32_t)(int8_t)v : (uint32_t)(int16_t)v;
                }
                reg_set(uc, d.reg, d.dst_size, v);
            } else {
                reg_set(uc, d.reg, d.size, v);
            }
        }
        uc->uc_mcontext.gregs[REG_EIP] += d.len;
        sim_hw_unlock();
        errno = saved_errno;
        return;
    }

    if (addr - SIM_REGS_BASE >= SIM_REGS_SIZE) {
        static const char msg[] = "sim: unsupported instruction on the AHB FIFO alias\n";
        (void)!write(2, msg, sizeof(msg) - 1);
        _exit(1);
    }
    /* Single step it. The hw lock stays held until the trap, so the page being
     * open, and the register being half way, is invisible to the engine. */
    t_step.active = true;
    t_step.write = is_write;
    t_step.addr = addr & ~3u;
    t_step.before = SIM_REG(t_step.addr);
    SIM_REG(t_step.addr) = bus_read_locked(t_step.addr);
    t_step.mask = uc->uc_sigmask;
    fill_mask(&uc->uc_sigmask);
    mprotect((void *)(uintptr_t)(addr & ~0xfffu), 0x1000, PROT_READ | PROT_WRITE);
    uc->uc_mcontext.gregs[REG_EFL] |= EFLAGS_TF;
    errno = saved_errno;
}

static void on_trap(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    if (!t_step.active) {
        struct sigaction dfl = {.sa_handler = SIG_DFL};
        __real_sigaction(SIGTRAP, &dfl, NULL);
        raise(SIGTRAP);
        return;
    }
    int saved_errno = errno;
    uint32_t after = SIM_REG(t_step.addr);
    mprotect((void *)(uintptr_t)(t_step.addr & ~0xfffu), 0x1000, PROT_NONE);
    SIM_REG(t_step.addr) = t_step.before;
    if (t_step.write) {
        bus_write_locked(t_step.addr, after);
    }
    t_step.active = false;
    uc->uc_sigmask = t_step.mask;
    uc->uc_mcontext.gregs[REG_EFL] &= ~EFLAGS_TF;
    sim_hw_unlock();
    errno = saved_errno;
}

__attribute__((constructor(101))) static void sim_boot(void)
{
    sim_pool_init();
    sim_flash_init();
    struct sigaction sa = {.sa_flags = SA_SIGINFO};
    fill_mask(&sa.sa_mask);
    sa.sa_sigaction = on_segv;
    __real_sigaction(SIGSEGV, &sa, NULL);
    sa.sa_sigaction = on_trap;
    __real_sigaction(SIGTRAP, &sa, NULL);

    sim_misc_reset();
    for (int i = 0; i < 3; i++) {
        sim_uart_reset(i);
    }
    for (int i = 0; i < 2; i++) {
        sim_i2s_reset(i);
    }
    sim_uart_routes_changed();
}
