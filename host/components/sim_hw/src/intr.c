/* intr.c - interrupt controller, and the esp_intr_alloc() API on top of it.
 *
 * In the FreeRTOS Linux port an "interrupt" is a signal: only the thread of the
 * running task has signals unblocked, and critical sections block them. So a
 * peripheral raises its line by sending SIGUSR2 to the process. The running
 * task is interrupted at once, or as soon as it leaves its critical section. */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_err.h"
#include "esp_intr_alloc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sim_hw.h"

#define SOURCES     71
#define SIG_IRQ     SIGUSR2
/* Give up holding time still for an ISR after this long. */
#define WAIT_MAX_NS 50000000ull

struct intr_handle_data_t {
    int source;
    uint32_t status_reg, status_mask;
    intr_handler_t fn;
    void *arg;
    volatile bool enabled;
    struct intr_handle_data_t *next;
};

extern __thread int t_sim_isr;
int __real_sigaction(int sig, const struct sigaction *act, struct sigaction *old);
extern void vPortYieldFromISR(void);

static struct intr_handle_data_t *volatile s_handlers[SOURCES];
static volatile uint8_t s_level[SOURCES];
static volatile uint64_t s_since[SOURCES];
static volatile int s_signalled;
static volatile int s_active = -1;      /* the source being served */
static volatile bool s_yield;

static void raise_irq(void)
{
    if (!__atomic_exchange_n(&s_signalled, 1, __ATOMIC_ACQ_REL)) {
        kill(getpid(), SIG_IRQ);
    }
}

static bool deliverable(int src)
{
    if (!s_level[src]) {
        return false;
    }
    for (struct intr_handle_data_t *h = s_handlers[src]; h; h = h->next) {
        if (h->enabled) {
            return true;
        }
    }
    return false;
}

void sim_irq_level(int src, bool level)
{
    if (level && !s_level[src]) {
        s_since[src] = sim_now_ns();
    }
    __atomic_store_n(&s_level[src], level, __ATOMIC_RELEASE);
    if (level && deliverable(src)) {
        raise_irq();
    }
}

bool sim_irq_waiting(int src)
{
    return deliverable(src) && sim_now_ns() - s_since[src] < WAIT_MAX_NS;
}

bool sim_irq_active(int src)
{
    return s_active == src;
}

void sim_yield_from_isr(void)
{
    s_yield = true;     /* as on the chip, the switch happens when the ISR returns */
}

static void on_irq(int sig)
{
    int saved_errno = errno;
    __atomic_store_n(&s_signalled, 0, __ATOMIC_RELEASE);
    t_sim_isr++;
    vPortEnterCritical();
    s_yield = false;
    for (int round = 0; round < 8; round++) {
        bool any = false;
        for (int src = 0; src < SOURCES; src++) {
            if (!deliverable(src)) {
                continue;
            }
            any = true;
            s_active = src;
            for (struct intr_handle_data_t *h = s_handlers[src]; h; h = h->next) {
                if (h->enabled && (!h->status_reg || (sim_bus_read(h->status_reg) & h->status_mask))) {
                    g_pool->irqs++;
                    h->fn(h->arg);
                }
            }
            s_active = -1;
        }
        if (!any) {
            break;
        }
    }
    for (int src = 0; src < SOURCES; src++) {
        if (deliverable(src)) {
            raise_irq();    /* still asserted: take it again after this one returns */
            break;
        }
    }
    if (s_yield && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
        s_yield = false;
        vPortYieldFromISR();
    }
    vPortExitCritical();
    t_sim_isr--;
    errno = saved_errno;
}

/* ---- esp_intr_alloc.h ---- */

esp_err_t esp_intr_alloc_intrstatus(int source, int flags, uint32_t reg, uint32_t mask,
                                    intr_handler_t handler, void *arg, intr_handle_t *ret)
{
    if (source < 0 || source >= SOURCES || !handler || (reg && !mask)) {
        return ESP_ERR_INVALID_ARG;
    }
    static bool installed;
    if (!installed) {
        installed = true;
        struct sigaction sa = {.sa_handler = on_irq};
        sigfillset(&sa.sa_mask);
        sigdelset(&sa.sa_mask, SIGSEGV);
        sigdelset(&sa.sa_mask, SIGTRAP);
        sigdelset(&sa.sa_mask, SIGINT);
        __real_sigaction(SIG_IRQ, &sa, NULL);
    }
    if (s_handlers[source] && !(flags & ESP_INTR_FLAG_SHARED)) {
        return ESP_ERR_NOT_FOUND;
    }
    struct intr_handle_data_t *h = calloc(1, sizeof(*h));
    if (!h) {
        return ESP_ERR_NO_MEM;
    }
    *h = (struct intr_handle_data_t) {
        .source = source, .status_reg = reg, .status_mask = mask, .fn = handler, .arg = arg,
        .enabled = !(flags & ESP_INTR_FLAG_INTRDISABLED),
    };
    sim_sig_t s;
    sim_sig_block(&s);
    h->next = s_handlers[source];
    s_handlers[source] = h;
    sim_sig_restore(&s);
    if (ret) {
        *ret = h;
    }
    if (deliverable(source)) {
        raise_irq();
    }
    return ESP_OK;
}

esp_err_t esp_intr_alloc(int source, int flags, intr_handler_t handler, void *arg, intr_handle_t *ret)
{
    return esp_intr_alloc_intrstatus(source, flags, 0, 0, handler, arg, ret);
}

esp_err_t esp_intr_alloc_bind(int source, int flags, intr_handler_t handler, void *arg,
                              intr_handle_t shared, intr_handle_t *ret)
{
    return esp_intr_alloc(source, flags, handler, arg, ret);
}

esp_err_t esp_intr_alloc_intrstatus_bind(int source, int flags, uint32_t reg, uint32_t mask, intr_handler_t handler,
                                         void *arg, intr_handle_t shared, intr_handle_t *ret)
{
    return esp_intr_alloc_intrstatus(source, flags, reg, mask, handler, arg, ret);
}

esp_err_t esp_intr_free(intr_handle_t handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    /* The hw lock keeps the engine from walking the list while it changes. */
    sim_sig_t s;
    sim_sig_block(&s);
    sim_hw_lock();
    struct intr_handle_data_t *volatile *p = &s_handlers[handle->source];
    while (*p && *p != handle) {
        p = (struct intr_handle_data_t *volatile *)&(*p)->next;
    }
    if (*p) {
        *p = handle->next;
    }
    sim_hw_unlock();
    sim_sig_restore(&s);
    free(handle);
    return ESP_OK;
}

esp_err_t esp_intr_enable(intr_handle_t handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    handle->enabled = true;
    if (deliverable(handle->source)) {
        raise_irq();
    }
    return ESP_OK;
}

esp_err_t esp_intr_disable(intr_handle_t handle)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    handle->enabled = false;
    return ESP_OK;
}

int esp_intr_get_cpu(intr_handle_t handle)
{
    return 0;
}

int esp_intr_get_intno(intr_handle_t handle)
{
    return handle->source;
}

esp_err_t esp_intr_set_in_iram(intr_handle_t handle, bool in_iram)
{
    return ESP_OK;
}
