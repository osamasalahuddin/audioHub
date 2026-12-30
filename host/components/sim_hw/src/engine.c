/* engine.c - the thread that makes time pass for the simulated peripherals.
 *
 * This is the hardware, not software running on it: a plain Linux thread that
 * FreeRTOS does not know about, and that needs nothing from the app.
 *
 * It advances each peripheral every 10 us. While data is moving it waits for the
 * next tick by watching the clock, which takes one CPU core: a sleeping thread
 * would be woken 40 us apart at best. When nothing moves, it sleeps. The models
 * compute what should have happened since the previous step from the clock, so
 * baud and sample rates stay exact even if Linux takes the CPU away for a while. */
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "sim_hw.h"

#define TICK_NS     10000
#define IDLE_NS     1000000
#define IDLE_AFTER  200         /* quiet ticks before slowing down */

static volatile int s_kicks;
static volatile bool s_idle;

uint64_t sim_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

/* A register write or new input gave the engine something to do. */
void sim_engine_kick(void)
{
    __atomic_add_fetch(&s_kicks, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_idle, __ATOMIC_SEQ_CST)) {
        syscall(SYS_futex, &s_kicks, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    }
}

static void wait_until(uint64_t when)
{
    static int cores;
    if (!cores) {
        cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
    }
    if (cores < 2) {        /* the app needs the only one */
        struct timespec t = {0, TICK_NS};
        nanosleep(&t, NULL);
        return;
    }
    while (sim_now_ns() < when) {
        __builtin_ia32_pause();
    }
}

static void *engine(void *arg)
{
    prctl(PR_SET_TIMERSLACK, 1);
    prctl(PR_SET_NAME, "sim_hw");
    int quiet = 0;
    for (;;) {
        int kicks = __atomic_load_n(&s_kicks, __ATOMIC_SEQ_CST);
        bool busy = false;
        uint64_t now = sim_now_ns();
        sim_hw_lock();
        sim_uart_step(now, &busy);
        sim_i2s_step(now, &busy);
        sim_bt_step(now, &busy);
        g_pool->engine_ticks++;
        sim_hw_unlock();

        quiet = busy ? 0 : quiet + 1;
        if (quiet < IDLE_AFTER) {
            wait_until(now + TICK_NS);
        } else {
            /* Nothing is moving on any wire: sleep until kicked, but look at
             * the shared memory inputs every millisecond. */
            struct timespec t = {0, IDLE_NS};
            __atomic_store_n(&s_idle, true, __ATOMIC_SEQ_CST);
            syscall(SYS_futex, &s_kicks, FUTEX_WAIT_PRIVATE, kicks, &t, NULL, 0);
            __atomic_store_n(&s_idle, false, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&s_kicks, __ATOMIC_SEQ_CST) != kicks) {
                quiet = 0;
            }
        }
    }
    return NULL;
}

__attribute__((weak)) void sim_bt_step(uint64_t now, bool *busy)
{
}

__attribute__((constructor(102))) static void sim_start_threads(void)
{
    /* Neither thread may ever be picked to run FreeRTOS signal handlers. */
    sigset_t all, old;
    sigfillset(&all);
    sigdelset(&all, SIGSEGV);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    pthread_t t;
    if (pthread_create(&t, NULL, engine, NULL) != 0) {
        perror("sim: pthread_create");
        exit(1);
    }
    pthread_detach(t);
    sim_server_start();
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    __atomic_store_n(&g_pool->magic, SIM_POOL_MAGIC, __ATOMIC_RELEASE);
}
