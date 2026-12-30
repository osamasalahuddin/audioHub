#include <pthread.h>
#include <stdlib.h>
#include "esp_intr_alloc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sim_hw.h"

typedef struct job {
    struct job *next;
    sim_job_fn fn;
    void *arg;
} job_t;

struct sim_worker {
    pthread_mutex_t lock;
    job_t *head, **tail;
    int irq;
    SemaphoreHandle_t sem;
};

static void worker_isr(void *arg)
{
    sim_worker_t *w = arg;
    BaseType_t woken = pdFALSE;
    sim_irq_level(w->irq, false);
    xSemaphoreGiveFromISR(w->sem, &woken);
    if (woken) {
        sim_yield_from_isr();
    }
}

static void worker_task(void *arg)
{
    sim_worker_t *w = arg;
    for (;;) {
        xSemaphoreTake(w->sem, portMAX_DELAY);
        for (;;) {
            sim_sig_t s;
            sim_sig_block(&s);
            pthread_mutex_lock(&w->lock);
            job_t *j = w->head;
            if (j) {
                w->head = j->next;
                if (!w->head) {
                    w->tail = &w->head;
                }
            }
            pthread_mutex_unlock(&w->lock);
            sim_sig_restore(&s);
            if (!j) {
                break;
            }
            j->fn(j->arg);
            free(j);
        }
    }
}

sim_worker_t *sim_worker_create(const char *name, int priority, int irq_source)
{
    sim_worker_t *w = calloc(1, sizeof(*w));
    configASSERT(w);
    pthread_mutex_init(&w->lock, NULL);
    w->tail = &w->head;
    w->irq = irq_source;
    w->sem = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(esp_intr_alloc(irq_source, 0, worker_isr, w, NULL));
    xTaskCreate(worker_task, name, 4096, w, priority, NULL);
    return w;
}

void sim_worker_post(sim_worker_t *w, sim_job_fn fn, void *arg)
{
    job_t *j = malloc(sizeof(*j));
    if (!j) {
        abort();
    }
    *j = (job_t) {.fn = fn, .arg = arg};
    sim_sig_t s;
    sim_sig_block(&s);
    pthread_mutex_lock(&w->lock);
    *w->tail = j;
    w->tail = &j->next;
    pthread_mutex_unlock(&w->lock);
    sim_irq_level(w->irq, true);
    sim_sig_restore(&s);
}
