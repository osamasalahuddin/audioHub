/* One interface, the SoftAP's, always 192.168.4.1/24 as ESP-IDF configures it. */
#include <string.h>
#include "esp_event.h"
#include "esp_netif.h"

ESP_EVENT_DEFINE_BASE(IP_EVENT);

struct esp_netif_obj { esp_netif_ip_info_t ip; };
static struct esp_netif_obj s_ap = {.ip = {
    .ip.addr = ESP_IP4TOADDR(192, 168, 4, 1), .gw.addr = ESP_IP4TOADDR(192, 168, 4, 1),
    .netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0)}};

esp_err_t esp_netif_init(void)
{
    return ESP_OK;
}

esp_err_t esp_netif_deinit(void)
{
    return ESP_ERR_NOT_SUPPORTED;   /* as in ESP-IDF */
}

esp_netif_t *esp_netif_create_default_wifi_ap(void)
{
    return &s_ap;
}

esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key)
{
    return key && !strcmp(key, "WIFI_AP_DEF") ? &s_ap : NULL;
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *info)
{
    if (!netif || !info) {
        return ESP_ERR_INVALID_ARG;
    }
    *info = netif->ip;
    return ESP_OK;
}
