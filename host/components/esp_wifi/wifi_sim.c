/* wifi_sim.c - the WiFi driver in SoftAP mode, and the stations that join it.
 *
 * Stations are created with "wifi.join" on the control channel. A station has a
 * MAC, an address from the DHCP range, and a host address (127.0.0.1 unless
 * given) where the program that plays it is running; see net_sim.c. */
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_private/wifi_os_adapter.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/interrupts.h"
#include "sim_hw.h"
#include "sim_net.h"

static const char *TAG = "wifi_sim";

ESP_EVENT_DEFINE_BASE(WIFI_EVENT);

/* WIFI_INIT_CONFIG_DEFAULT() refers to these. */
wifi_osi_funcs_t g_wifi_osi_funcs;
const wpa_crypto_funcs_t g_wifi_default_wpa_crypto_funcs;

#define STATIONS 10
static struct station {
    volatile bool used;
    uint8_t mac[6];
    uint8_t aid;
    int rssi;
    uint32_t ip, host;
} s_sta[STATIONS];

static sim_worker_t *s_worker;
static bool s_init, s_started;
static wifi_mode_t s_mode = WIFI_MODE_NULL;
static wifi_config_t s_ap;
static wifi_ps_type_t s_ps = WIFI_PS_MIN_MODEM;

bool sim_net_station(uint32_t ip, uint32_t *host)
{
    for (int i = 0; i < STATIONS; i++) {
        if (s_sta[i].used && s_sta[i].ip == ip) {
            *host = s_sta[i].host;
            return true;
        }
    }
    return false;
}

bool sim_net_from_host(uint32_t host, uint32_t *ip)
{
    for (int i = 0; i < STATIONS; i++) {
        if (s_sta[i].used && s_sta[i].host == host) {
            *ip = s_sta[i].ip;
            return true;
        }
    }
    return false;
}

static const char *join(const cJSON *m, cJSON *out)
{
    if (!s_started || !(s_mode & WIFI_MODE_AP)) {
        return "the SoftAP is not running";
    }
    struct station st = {.rssi = (int)sim_json_num(m, "rssi", -45)};
    int slot = -1, count = 0;
    unsigned aids = 0;
    for (int i = STATIONS - 1; i >= 0; i--) {
        if (s_sta[i].used) {
            count++;
            aids |= 1u << s_sta[i].aid;
        } else {
            slot = i;
        }
    }
    if (count >= s_ap.ap.max_connection || slot < 0) {
        return "the SoftAP already has max_connection stations";
    }
    unsigned b[6] = {0x02, 0, 0, 0, 0, slot + 1};
    const char *mac = sim_json_str(m, "mac", NULL);
    if (mac && sscanf(mac, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return "mac must look like 02:00:00:00:00:01";
    }
    for (int i = 0; i < 6; i++) {
        st.mac[i] = b[i];
    }
    const char *pw = sim_json_str(m, "password", NULL);
    if (pw && s_ap.ap.authmode != WIFI_AUTH_OPEN && strcmp(pw, (char *)s_ap.ap.password)) {
        wifi_event_ap_wrong_password_t e;
        memcpy(e.mac, st.mac, 6);
        esp_event_post(WIFI_EVENT, WIFI_EVENT_AP_WRONG_PASSWORD, &e, sizeof(e), portMAX_DELAY);
        return "wrong password";
    }
    const char *ip = sim_json_str(m, "ip", NULL), *host = sim_json_str(m, "host", "127.0.0.1");
    uint32_t dummy;
    if (ip) {
        if (inet_pton(AF_INET, ip, &st.ip) != 1 || (st.ip & htonl(0xffffff00)) != inet_addr("192.168.4.0")) {
            return "ip must be in 192.168.4.0/24";
        }
        if (sim_net_station(st.ip, &dummy)) {
            return "that address is in use";
        }
    } else {
        int n = 2;      /* the DHCP server hands out .2 first */
        do {
            st.ip = htonl(0xc0a80400u + n++);
        } while (sim_net_station(st.ip, &dummy));
    }
    if (inet_pton(AF_INET, host, &st.host) != 1) {
        return "host must be an IPv4 address";
    }
    for (st.aid = 1; aids & (1u << st.aid); st.aid++) {
    }

    wifi_event_ap_staconnected_t e = {.aid = st.aid};
    memcpy(e.mac, st.mac, 6);
    esp_event_post(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, &e, sizeof(e), portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(50));      /* DHCP takes a moment */
    s_sta[slot] = st;
    s_sta[slot].used = true;
    g_pool->wifi.stations = count + 1;
    ip_event_ap_staipassigned_t a = {.esp_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF"), .ip.addr = st.ip};
    memcpy(a.mac, st.mac, 6);
    esp_event_post(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, &a, sizeof(a), portMAX_DELAY);

    char text[24];
    snprintf(text, sizeof(text), IPSTR, IP2STR(&a.ip));
    cJSON_AddStringToObject(out, "ip", text);
    cJSON_AddNumberToObject(out, "aid", st.aid);
    return NULL;
}

static void remove_station(struct station *s, int reason)
{
    wifi_event_ap_stadisconnected_t e = {.aid = s->aid, .reason = reason};
    memcpy(e.mac, s->mac, 6);
    s->used = false;
    g_pool->wifi.stations--;
    sim_net_station_gone(s->ip);
    esp_event_post(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, &e, sizeof(e), portMAX_DELAY);
}

static const char *leave(const cJSON *m)
{
    const char *ip = sim_json_str(m, "ip", NULL);
    int reason = (int)sim_json_num(m, "reason", WIFI_REASON_ASSOC_LEAVE);
    bool found = false;
    for (int i = 0; i < STATIONS; i++) {
        if (s_sta[i].used && (!ip || inet_addr(ip) == s_sta[i].ip)) {
            remove_station(&s_sta[i], reason);
            found = true;
        }
    }
    return found ? NULL : "no such station";
}

static void job_command(void *arg)
{
    sim_req_t *req = arg;
    const char *cmd = sim_json_str(req->msg, "cmd", "") + 5, *err = NULL;
    cJSON *out = cJSON_CreateObject();
    if (!strcmp(cmd, "join")) {
        err = join(req->msg, out);
    } else if (!strcmp(cmd, "leave")) {
        err = leave(req->msg);
    } else if (!strcmp(cmd, "link")) {
        double loss = sim_json_num(req->msg, "loss_pct", g_sim_net_loss);
        if (loss < 0 || loss > 100) {
            err = "loss_pct is 0 to 100";
        } else {
            g_sim_net_loss = loss;
        }
    } else {
        err = "unknown command";
    }
    sim_ctl_reply(req, err, out);
}

static bool on_command(sim_req_t *req)
{
    sim_worker_post(s_worker, job_command, req);
    return true;
}

/* ---- esp_wifi.h ---- */

esp_err_t esp_wifi_init(const wifi_init_config_t *cfg)
{
    if (!cfg || cfg->magic != WIFI_INIT_CONFIG_MAGIC) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_worker) {
        s_worker = sim_worker_create("wifi", configMAX_PRIORITIES - 2, ETS_WIFI_MAC_INTR_SOURCE);
    }
    s_init = true;
    s_mode = WIFI_MODE_STA;
    sim_ctl_register("wifi.", on_command);
    return ESP_OK;
}

#define NEED_INIT() do { if (!s_init) return ESP_ERR_WIFI_NOT_INIT; } while (0)

esp_err_t esp_wifi_set_mode(wifi_mode_t mode)
{
    NEED_INIT();
    if (mode != WIFI_MODE_AP && mode != WIFI_MODE_NULL) {
        ESP_LOGE(TAG, "only SoftAP mode is simulated");
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_mode = mode;
    return ESP_OK;
}

esp_err_t esp_wifi_get_mode(wifi_mode_t *mode)
{
    NEED_INIT();
    *mode = s_mode;
    return ESP_OK;
}

esp_err_t esp_wifi_set_config(wifi_interface_t ifx, wifi_config_t *conf)
{
    NEED_INIT();
    if (!conf) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ifx != WIFI_IF_AP || !(s_mode & WIFI_MODE_AP)) {
        return ESP_ERR_WIFI_MODE;
    }
    size_t pw = strnlen((char *)conf->ap.password, sizeof(conf->ap.password));
    if (conf->ap.authmode != WIFI_AUTH_OPEN && pw < 8) {
        return ESP_ERR_WIFI_PASSWORD;
    }
    s_ap = *conf;
    size_t len = conf->ap.ssid_len ? conf->ap.ssid_len : strnlen((char *)conf->ap.ssid, 32);
    memset(g_pool->wifi.ssid, 0, sizeof(g_pool->wifi.ssid));
    memcpy(g_pool->wifi.ssid, conf->ap.ssid, len < 32 ? len : 32);
    g_pool->wifi.channel = conf->ap.channel ? conf->ap.channel : 1;
    return ESP_OK;
}

esp_err_t esp_wifi_get_config(wifi_interface_t ifx, wifi_config_t *conf)
{
    NEED_INIT();
    if (ifx != WIFI_IF_AP || !conf) {
        return ESP_ERR_INVALID_ARG;
    }
    *conf = s_ap;
    return ESP_OK;
}

esp_err_t esp_wifi_start(void)
{
    NEED_INIT();
    if (!s_started) {
        s_started = true;
        g_pool->wifi.ap_started = s_mode == WIFI_MODE_AP;
        esp_event_post(WIFI_EVENT, WIFI_EVENT_AP_START, NULL, 0, portMAX_DELAY);
    }
    return ESP_OK;
}

esp_err_t esp_wifi_stop(void)
{
    NEED_INIT();
    if (s_started) {
        for (int i = 0; i < STATIONS; i++) {
            if (s_sta[i].used) {
                remove_station(&s_sta[i], WIFI_REASON_AUTH_LEAVE);
            }
        }
        s_started = false;
        g_pool->wifi.ap_started = 0;
        esp_event_post(WIFI_EVENT, WIFI_EVENT_AP_STOP, NULL, 0, portMAX_DELAY);
    }
    return ESP_OK;
}

esp_err_t esp_wifi_deinit(void)
{
    NEED_INIT();
    if (s_started) {
        return ESP_ERR_WIFI_NOT_STOPPED;
    }
    s_init = false;
    return ESP_OK;
}

esp_err_t esp_wifi_set_ps(wifi_ps_type_t type)
{
    s_ps = type;
    return ESP_OK;
}

esp_err_t esp_wifi_get_ps(wifi_ps_type_t *type)
{
    *type = s_ps;
    return ESP_OK;
}

esp_err_t esp_wifi_config_80211_tx(wifi_interface_t ifx, wifi_tx_rate_config_t *config)
{
    NEED_INIT();
    return config ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t esp_wifi_ap_get_sta_list(wifi_sta_list_t *list)
{
    NEED_INIT();
    if (!list) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(list, 0, sizeof(*list));
    for (int i = 0; i < STATIONS; i++) {
        if (s_sta[i].used) {
            memcpy(list->sta[list->num].mac, s_sta[i].mac, 6);
            list->sta[list->num++].rssi = s_sta[i].rssi;
        }
    }
    return ESP_OK;
}

esp_err_t esp_wifi_deauth_sta(uint16_t aid)
{
    NEED_INIT();
    for (int i = 0; i < STATIONS; i++) {
        if (s_sta[i].used && (aid == 0 || s_sta[i].aid == aid)) {
            remove_station(&s_sta[i], WIFI_REASON_AUTH_LEAVE);
        }
    }
    return ESP_OK;
}
