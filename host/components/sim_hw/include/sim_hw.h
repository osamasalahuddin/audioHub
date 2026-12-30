/* sim_hw.h - interface between the hardware models and the rest of the host build. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sim_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- pool ---- */
extern sim_pool_t *g_pool;

/* The model's own view of a register; never traps and has no side effects. */
#define SIM_REG(addr) (*(volatile uint32_t *)((uint8_t *)g_pool + SIM_REGS_OFF + ((uint32_t)(addr) - SIM_REGS_BASE)))

void sim_pool_init(void);

uint32_t sim_ring_used(const sim_ring_t *r);
uint32_t sim_ring_space(const sim_ring_t *r);
/* "out" rings: overwrites whatever a slow reader has not picked up. */
void sim_ring_put(sim_ring_t *r, const void *data, uint32_t len);
/* "in" rings: returns how much fitted / how much there was. */
uint32_t sim_ring_push(sim_ring_t *r, const void *data, uint32_t len);
uint32_t sim_ring_pull(sim_ring_t *r, void *data, uint32_t len);
/* Read an "out" ring at a private position. Returns bytes copied; adds to *lost if lapped. */
uint32_t sim_ring_peek(const sim_ring_t *r, uint32_t *pos, void *data, uint32_t len, uint32_t *lost);

/* ---- flash image (esp32_support/src/flash.c) ---- */
void sim_flash_init(void);

/* ---- register bus (trap.c) ---- */
/* What a CPU load or store does, side effects included. The recompiled drivers
 * reach these through WRITE_PERI_REG/READ_PERI_REG; every other access arrives
 * here through the page fault trap. */
uint32_t sim_bus_read(uint32_t addr);
void sim_bus_write(uint32_t addr, uint32_t val);

/* ---- locking ---- */
/* Mask FreeRTOS "interrupts" (signals) on this thread. Nests. */
typedef struct { unsigned long mask[32]; int skip; } sim_sig_t;
void sim_sig_block(sim_sig_t *s);
void sim_sig_restore(const sim_sig_t *s);
/* Protects all model state. Take it with signals blocked. */
void sim_hw_lock(void);
void sim_hw_unlock(void);

/* ---- interrupt controller (intr.c) ---- */
void sim_irq_level(int source, bool level);
/* True while an asserted interrupt is still waiting for its ISR to deal with it.
 * On the chip that takes a few microseconds, on a busy PC it can take
 * milliseconds. Models use this to hold time still instead of overflowing. */
bool sim_irq_waiting(int source);
/* True while its ISR is running. */
bool sim_irq_active(int source);
void sim_yield_from_isr(void);

/* ---- engine (engine.c) ---- */
uint64_t sim_now_ns(void);
void sim_engine_kick(void);

/* ---- peripheral models ---- */
void sim_uart_reset(int n);
void sim_uart_step(uint64_t now, bool *busy);
bool sim_uart_write(uint32_t addr, uint32_t val);
bool sim_uart_read(uint32_t addr, uint32_t *val);
void sim_uart_routes_changed(void);
const char *sim_uart_inject_error(int n, const char *kind);

void sim_i2s_reset(int n);
void sim_i2s_step(uint64_t now, bool *busy);
bool sim_i2s_write(uint32_t addr, uint32_t val);

void sim_misc_reset(void);
bool sim_misc_write(uint32_t addr, uint32_t val);
bool sim_periph_clocked(uint32_t clk_bit, uint32_t rst_bit);
int sim_gpio_out_pin(uint32_t signal);
int sim_gpio_in_pin(uint32_t signal);
const char *sim_gpio_set_input(int pin, int level);
int sim_gpio_level(int pin);
void sim_dac_update(void);

/* Called by the engine with the hw lock held. */
void sim_bt_step(uint64_t now, bool *busy);

extern uint32_t g_sim_apll_hz;

/* ---- outside world (server.c, control.c) ---- */
void sim_server_start(void);

struct cJSON;
typedef struct {
    int client;             /* who to answer; opaque */
    struct cJSON *msg;      /* the command object */
} sim_req_t;
/* A handler that returns true has taken ownership of the request, and must pass it to sim_ctl_reply(). */
typedef bool (*sim_cmd_fn)(sim_req_t *req);
/* Handles every command that starts with `prefix`, for instance "bt.". */
void sim_ctl_register(const char *prefix, sim_cmd_fn fn);
/* Reply; error == NULL means ok. `extra` (may be NULL) is merged in and freed. Frees req. */
void sim_ctl_reply(sim_req_t *req, const char *error, struct cJSON *extra);
/* Broadcast {"evt": name, ...fields}. Takes ownership of `fields`, which may be NULL. */
void sim_ctl_event(const char *name, struct cJSON *fields);
void sim_ctl_exec_line(int client, char *line);
void sim_server_send(int client, const char *line, size_t len);

const char *sim_json_str(const struct cJSON *o, const char *key, const char *def);
double sim_json_num(const struct cJSON *o, const char *key, double def);
bool sim_json_bool(const struct cJSON *o, const char *key, bool def);

/* ---- worker (worker.c) ---- */
/* A FreeRTOS task that runs jobs posted from anywhere, including threads that
 * FreeRTOS does not know about: posting raises a simulated interrupt, whose ISR
 * wakes the task. This is how commands from outside reach the app's callbacks. */
typedef struct sim_worker sim_worker_t;
typedef void (*sim_job_fn)(void *arg);
sim_worker_t *sim_worker_create(const char *name, int priority, int irq_source);
void sim_worker_post(sim_worker_t *w, sim_job_fn fn, void *arg);
#ifdef __cplusplus
}
#endif
