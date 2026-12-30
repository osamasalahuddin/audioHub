/* control.c - the JSON control channel: command dispatch, and the commands that
 * concern the wires (uart, gpio, status). Bluetooth and WiFi register theirs.
 *
 *   request:  {"cmd": "uart.cts", "port": 2, "level": 0, "id": 7}
 *   reply:    {"ok": true, "id": 7}   or   {"ok": false, "error": "...", "id": 7}
 *   event:    {"evt": "bt.call", ...} */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "sim_hw.h"

static struct { const char *prefix; sim_cmd_fn fn; } s_fn[8];
static int s_fns;

const char *sim_json_str(const cJSON *o, const char *key, const char *def)
{
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(i) ? i->valuestring : def;
}

double sim_json_num(const cJSON *o, const char *key, double def)
{
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(i) ? i->valuedouble : cJSON_IsBool(i) ? cJSON_IsTrue(i) : def;
}

bool sim_json_bool(const cJSON *o, const char *key, bool def)
{
    return sim_json_num(o, key, def) != 0;
}

void sim_ctl_register(const char *prefix, sim_cmd_fn fn)
{
    for (int i = 0; i < s_fns; i++) {
        if (s_fn[i].fn == fn) {
            return;
        }
    }
    s_fn[s_fns].prefix = prefix;
    s_fn[s_fns].fn = fn;
    __atomic_add_fetch(&s_fns, 1, __ATOMIC_RELEASE);
}

static void send_json(int client, cJSON *o)
{
    char *t = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (t) {
        size_t n = strlen(t);
        t[n] = '\n';        /* over the terminator: we pass the length */
        sim_server_send(client, t, n + 1);
        cJSON_free(t);
    }
}

void sim_ctl_reply(sim_req_t *req, const char *error, cJSON *extra)
{
    cJSON *o = extra ? extra : cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", error == NULL);
    if (error) {
        cJSON_AddStringToObject(o, "error", error);
    }
    cJSON *id = req->msg ? cJSON_DetachItemFromObjectCaseSensitive(req->msg, "id") : NULL;
    if (id) {
        cJSON_AddItemToObject(o, "id", id);
    }
    send_json(req->client, o);
    cJSON_Delete(req->msg);
    free(req);
}

void sim_ctl_event(const char *name, cJSON *fields)
{
    cJSON *o = fields ? fields : cJSON_CreateObject();
    cJSON_AddStringToObject(o, "evt", name);
    send_json(0, o);
}

/* ---- built-in commands ---- */

static cJSON *status_json(void)
{
    cJSON *o = cJSON_CreateObject(), *a, *j;
    sim_pool_t *p = g_pool;
    cJSON_AddNumberToObject(o, "pid", p->pid);
    cJSON_AddNumberToObject(o, "reg_traps", p->reg_traps);
    cJSON_AddNumberToObject(o, "reg_fast", p->reg_fast);
    cJSON_AddNumberToObject(o, "irqs", p->irqs);
#define N(field) cJSON_AddNumberToObject(j, #field, s->field)
    a = cJSON_AddArrayToObject(o, "uart");
    for (int i = 0; i < 3; i++) {
        sim_uart_status_t *s = &p->uart[i];
        cJSON_AddItemToArray(a, j = cJSON_CreateObject());
        N(enabled); N(baud); N(data_bits); N(parity); N(stop_bits_x2); N(tx_pin); N(rx_pin); N(tx_fifo); N(rx_fifo);
        N(tx_bytes); N(rx_bytes); N(rx_overflows); N(tx_unrouted); N(cts);
    }
    a = cJSON_AddArrayToObject(o, "i2s");
    for (int i = 0; i < 2; i++) {
        sim_i2s_status_t *s = &p->i2s[i];
        cJSON_AddItemToArray(a, j = cJSON_CreateObject());
        N(tx_running); N(tx_rate); N(tx_bits); N(tx_channels); N(dout_pin); N(bck_pin); N(ws_pin); N(tx_bytes);
        N(tx_dma_errors); N(dac_mode); N(rx_running); N(rx_rate); N(rx_bits); N(rx_channels); N(din_pin); N(rx_bytes);
    }
    {
        sim_dac_status_t *s = &p->dac;
        j = cJSON_AddObjectToObject(o, "dac");
        N(enabled); N(rate); N(samples);
        cJSON_AddNumberToObject(j, "level0", s->level[0]);
        cJSON_AddNumberToObject(j, "level1", s->level[1]);
    }
    {
        sim_bt_status_t *s = &p->bt;
        j = cJSON_AddObjectToObject(o, "bt");
        N(stack_up); N(connectable); N(discoverable); N(connected); N(streaming); N(sample_rate); N(channels);
        N(packets); N(packets_lost); N(pcm_bytes); N(underruns);
        cJSON_AddStringToObject(j, "device_name", s->device_name);
    }
    {
        sim_wifi_status_t *s = &p->wifi;
        j = cJSON_AddObjectToObject(o, "wifi");
        N(ap_started); N(channel); N(stations); N(udp_tx); N(udp_dropped); N(tcp_tx_bytes);
        cJSON_AddStringToObject(j, "ssid", s->ssid);
    }
#undef N
    return o;
}

static bool builtin(sim_req_t *req, const char *cmd)
{
    const cJSON *m = req->msg;
    const char *err = NULL;
    cJSON *extra = NULL;
    if (!strcmp(cmd, "status")) {
        extra = status_json();
    } else if (!strcmp(cmd, "uart.cts") || !strcmp(cmd, "uart.error")) {
        int port = (int)sim_json_num(m, "port", 2);
        if (port < 0 || port > 2) {
            err = "port must be 0, 1 or 2";
        } else {
            sim_hw_lock();
            if (cmd[5] == 'c') {
                g_pool->uart[port].cts = sim_json_bool(m, "level", true);
            } else {
                err = sim_uart_inject_error(port, sim_json_str(m, "kind", ""));
            }
            sim_hw_unlock();
            sim_engine_kick();
        }
    } else if (!strcmp(cmd, "gpio.set") || !strcmp(cmd, "gpio.release")) {
        sim_hw_lock();
        err = sim_gpio_set_input((int)sim_json_num(m, "pin", -1), cmd[5] == 's' ? sim_json_bool(m, "level", true) : -1);
        sim_hw_unlock();
    } else if (!strcmp(cmd, "gpio.get")) {
        int pin = (int)sim_json_num(m, "pin", -1);
        if (pin < 0 || pin > 39) {
            err = "no such pin";
        } else {
            extra = cJSON_CreateObject();
            cJSON_AddNumberToObject(extra, "level", sim_gpio_level(pin));
        }
    } else {
        return false;
    }
    sim_ctl_reply(req, err, extra);
    return true;
}

/* Runs on the server thread. */
void sim_ctl_exec_line(int client, char *line)
{
    sim_req_t *req = calloc(1, sizeof(*req));
    if (!req) {
        return;
    }
    req->client = client;
    req->msg = cJSON_Parse(line);
    const char *cmd = req->msg ? sim_json_str(req->msg, "cmd", NULL) : NULL;
    if (!cmd) {
        sim_ctl_reply(req, req->msg ? "no \"cmd\"" : "not valid JSON", NULL);
        return;
    }
    if (builtin(req, cmd)) {
        return;
    }
    int n = __atomic_load_n(&s_fns, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) {
        if (!strncmp(cmd, s_fn[i].prefix, strlen(s_fn[i].prefix)) && s_fn[i].fn(req)) {
            return;
        }
    }
    sim_ctl_reply(req, !strncmp(cmd, "bt.", 3) || !strncmp(cmd, "wifi.", 5)
                  ? "unknown command, or the app has not started that peripheral yet" : "unknown command", NULL);
}
